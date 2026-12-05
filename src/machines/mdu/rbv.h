// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// rbv.h
// Public interface for the RBV ("RAM-Based Video") chip used by the
// Macintosh IIci (and, in its V8 variant, the IIsi/LC family).  RBV lives
// at physical $50F26000 and subsumes the VIA2 role of the IIcx-family
// machines: it aggregates slot / SCSI / sound interrupts into a single
// 68030 IPL-2 assertion, owns the soft-power-off and cache-control bits,
// and exposes the built-in-video monitor-sense + depth register.  The
// framebuffer itself is owned by the builtin_rbv_video NuBus card; RBV
// only carries the depth/monitor register and the slot-0 video IRQ.
//
// Register names are taken verbatim from Apple's HardwarePrivateEqu.a
// (RBV block, lines 816-916).

#ifndef RBV_H
#define RBV_H

#include "checkpoint.h"
#include "common.h"
#include "memory.h"
#include "reg_port.h"

#include <stdbool.h>
#include <stdint.h>

struct rbv;
typedef struct rbv rbv_t;

// RBV silicon variant.  The IIci uses the original RBV; the IIsi uses the
// "V8" superset (called VISA in the IIsi ROM).  The register file is identical
// in size and layout (eight 8-bit registers at the same offsets); only a few
// bit names and the companion VDAC part (Bt450 vs Bt478) differ, none of which
// changes the functional model — so the variant is carried for naming /
// inspection and to gate any future V8-only side effects.
typedef enum rbv_variant {
    RBV_VARIANT_IICI = 0,
    RBV_VARIANT_V8_IISI = 1,
    // The V8-lineage decoders of the low-cost 68030 boards (the LC II's V8,
    // the Classic II's Eagle, the Color Classic's Spice): no soft power-off
    // bit in register 0, the expansion register carries the RAM/VRAM decode
    // (rbv_set_exp_callback), and a write to the slot-interrupt register
    // clears the frame interrupt (the built-in video driver acknowledges its
    // VBL by writing $40 there).
    RBV_VARIANT_V8 = 2,
} rbv_variant_t;

// === Lifecycle ==============================================================

// Create an RBV instance with `sense3` strapped on its monitor-sense lines
// (RvMonP bits 3-5: 6 = Macintosh II 13" RGB, 7 = nothing connected),
// optionally restoring plain-data state -- the strap with it -- from a
// checkpoint.  Does not register itself in the memory map — the machine's
// I/O island decodes the $50F26000 window and calls rbv_reg_port.
rbv_t *rbv_init(rbv_variant_t variant, uint8_t sense3);

// The chip as the build engine makes it (machine_build.h): `rbv`, a node of
// rbv_class with these parameters.
typedef struct rbv_params {
    rbv_variant_t variant;
    uint8_t sense; // the monitor strapped on its sense lines (7: nothing connected)
} rbv_params_t;
struct class_desc;
extern const struct class_desc rbv_class;
// Load a saved RBV over one as built (rbv_checkpoint's block).
void rbv_load(rbv_t *rbv, checkpoint_t *cp);
// The RBV's node in the machine's tree.
struct object;
struct object *rbv_object(rbv_t *rbv);
void rbv_delete(rbv_t *rbv);
// /RESET: the registers back to their power-on values, keeping the wiring,
// the monitor-sense strap and the live interrupt sources driven by other chips.
void rbv_reset(rbv_t *rbv);
void rbv_checkpoint(rbv_t *rbv, checkpoint_t *cp);
// The RBV's checkpoint part-save function (machine_parts.h), defined in
// rbv_board.c and shared by the V8 family.
void part_save_rbv(void *obj, checkpoint_t *cp);
// Its part-load function, beside it.
void part_load_rbv(void *obj, checkpoint_t *cp);

// === Wiring =================================================================

// The chip's registers by their offsets in its own space, as a register port
// (the MDU and V8 islands decode the window).
extern const reg_port8_t rbv_reg_port;

// Combined-interrupt callback — fires whenever RBV's aggregated interrupt
// state changes.  The machine routes this to its IPL-2 source.
void rbv_set_irq_callback(rbv_t *rbv, void (*cb)(void *ctx, bool active), void *ctx);

// Soft-power-off callback — fires on the RvPowerOff (RvDataB bit 2) 1→0 edge.
void rbv_set_power_off_callback(rbv_t *rbv, void (*cb)(void *ctx), void *ctx);

// Video depth-change callback — fires when the RvMonP depth field (bits 0-2)
// changes.  `depth_code`: 0 = 1 bpp, 1 = 2 bpp, 2 = 4 bpp, 3 = 8 bpp.
// RvMonP's RvVIDOff bit, reported when it CHANGES.  Separate from the mode
// callback because the driver sets the two bits independently: it blanks,
// reprograms the depth, then unblanks.
void rbv_set_blank_callback(rbv_t *rbv, void (*cb)(void *ctx, bool video_off), void *ctx);

void rbv_set_mode_callback(rbv_t *rbv, void (*cb)(void *ctx, int depth_code), void *ctx);

// Expansion-register (register 1, $50F26001) write callback: fires on every write with
// the new value.  The V8 family decodes its RAM bank sizes from it.
void rbv_set_exp_callback(rbv_t *rbv, void (*cb)(void *ctx, uint8_t value), void *ctx);

// The expansion register's current value.
uint8_t rbv_exp(rbv_t *rbv);

// RvDataB (register 0, $50F26000) write callback: fires on every write with
// the new value.  The Macintosh LC's V8 selects its address map with bit 3.
void rbv_set_datab_callback(rbv_t *rbv, void (*cb)(void *ctx, uint8_t value), void *ctx);

// RvDataB's current value.
uint8_t rbv_datab(rbv_t *rbv);

// === Interrupt sources ======================================================

// Slot interrupt assert / clear.  slot 0 = built-in video (RvIRQ0), slots
// 1-6 = NuBus.  Gated by RvSEnb before contributing to RvAnySlot / IPL.
void rbv_assert_slot_irq(rbv_t *rbv, int slot);
void rbv_clear_slot_irq(rbv_t *rbv, int slot);

// SCSI IRQ (RvSCSIRQ) and DRQ (RvSCSIDRQ) level inputs from the 5380 model.
void rbv_set_scsi_irq(rbv_t *rbv, bool active);
void rbv_set_scsi_drq(rbv_t *rbv, bool active);

// Apple Sound Chip IRQ (RvSndIRQ) level input.  Unwired on the IIci in v1
// (matches the IIfx, whose ASC has no IRQ callback), kept for completeness.
void rbv_set_snd_irq(rbv_t *rbv, bool active);

// === Configuration ==========================================================

// Current video depth code (0..3) latched in RvMonP bits 0-2.
int rbv_current_depth(rbv_t *rbv);

#endif // RBV_H
