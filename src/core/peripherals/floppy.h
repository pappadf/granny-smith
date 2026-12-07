// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// floppy.h
// Public interface for the unified floppy disk controller module.
// Supports the IWM (Mac Plus), SWIM (SE/30), SWIM3 (Power Macintosh) and New
// Age (AV Quadras) controller types.

#ifndef FLOPPY_H
#define FLOPPY_H

// === Includes ===
#include "checkpoint.h"
#include "common.h"
#include "image.h"
#include "line.h"
#include "memory.h"
#include "reg_port.h"
#include "scheduler.h"

#include <stdbool.h>

// Drive slots on the controller: 0 = internal, 1 = external/second bay.
// Public because callers outside the module validate a drive index against it
// (system.c's `fd insert`); floppy_internal.h's NUM_DRIVES is defined from it.
#define FLOPPY_NUM_DRIVES 2

// === Controller Types ===
typedef enum floppy_type {
    FLOPPY_TYPE_IWM = 0, // IWM-only (Mac Plus)
    FLOPPY_TYPE_SWIM = 1, // SWIM dual-mode IWM+ISM (SE/30)
    FLOPPY_TYPE_SWIM3 = 2, // SWIM III, controller-driven (PDM 6100/7100/8100)
    FLOPPY_TYPE_NEW_AGE = 3, // New Age (µPD72070), controller-driven (Quadra 840AV / Centris 660AV)
} floppy_type_t;

// === Type Definitions ===
// Opaque floppy controller type
struct floppy;
typedef struct floppy floppy_t;

// === Lifecycle (Constructor / Destructor / Checkpoint) ===
// Initializes a floppy controller of the given type.  It maps nothing: the
// board decodes the chip's window and calls its register port.
// `n_drives` is how many of the controller's FLOPPY_NUM_DRIVES the machine
// cables (its profile's floppy_slots): the chip always has two drive
// selects, but drives past n_drives are not in the object model and refuse an
// insert.
floppy_t *floppy_init(floppy_type_t type, struct scheduler *scheduler, int n_drives);

// How many drives the controller was built with (or restored with).
int floppy_drive_count(const floppy_t *floppy);
// Frees all resources associated with the floppy controller
// Bus /RESET: controller registers, mode latches and motor enable back to
// power-on.  Media, decoded tracks and head position are NOT disturbed.
void floppy_reset(floppy_t *floppy);

void floppy_delete(floppy_t *floppy);
// The controller's checkpoint block is its node's, and each drive's is its
// drive object's (<floppy>.drive[N]): the object model's lifecycle saves
// and loads them.

// === Operations ===
// Inserts a disk image into the specified drive
int floppy_insert(floppy_t *floppy, int drive, image_t *disk);
// Returns whether a disk is currently inserted in the specified drive
bool floppy_is_inserted(floppy_t *floppy, int drive);
// Sets the VIA-driven SEL signal for head selection
void floppy_set_sel_signal(floppy_t *floppy, bool sel);

// The spindle speed, in rpm, that the board's disk-speed PWM commands of a
// drive without speed control of its own (the 128K/512K 400K drive): its
// /TACH then follows it instead of the drive's track zone.  0 restores the
// self-regulating drive.
void floppy_set_pwm_rpm(floppy_t *floppy, double rpm);

// The drive-select input: a board whose logic gates the drive-enable lines
// with a select line of its own (the SE's vDriveSel picks the lower or the
// upper internal drive for /ENBL1) connects its line here, in its connect
// step, and the controller reads its level on each drive select -- high
// steers /ENBL1 to drive 1, low to drive 0, and /ENBL2 then reaches no
// drive.  Unconnected (NULL), /ENBL1 reaches drive 0 and /ENBL2 drive 1.
const line_t **floppy_drive_sel_in(floppy_t *floppy);
// The SWIM register file, addressed by INDEX (0-15).  Whoever owns the bus
// window maps addresses onto the index -- the chip never sees an address.
// Mirrors swim3_read / swim3_write.
uint8_t floppy_swim_read(floppy_t *floppy, unsigned reg);
// The same register without the read's side effects (memory_interface_t.peek_*).
uint8_t floppy_swim_peek(floppy_t *floppy, unsigned reg);
void floppy_swim_write(floppy_t *floppy, unsigned reg, uint8_t value);

// An IWM or SWIM controller's register file by its four select pins (0-15),
// and the same as a register port.  The chip knows no address: its decoder
// wires the pins.  A read with `peek` moves no state line.
uint8_t floppy_reg_read(floppy_t *floppy, unsigned reg, bool peek);
void floppy_reg_write(floppy_t *floppy, unsigned reg, uint8_t value);
extern const reg_port8_t floppy_reg_port;
// Frees and clears a drive's cached GCR track buffers.  Call after writing to
// the drive's image behind the controller's back (the IIfx/Q900 IOP block
// path), so the next read re-encodes from the image rather than serving stale
// nibbles; also used by the eject paths, which must not leak the buffers.
// Does NOT flush modified tracks — the caller decides whether they matter.
void floppy_drive_drop_tracks(floppy_t *floppy, unsigned drive);

// === Object-model accessors =================================================
//
// Read-only views over the floppy controller and its two drive slots
// used by `floppy` / `floppy.drives` object classes. Drive index is
// 0 (internal) or 1 (external). Out-of-range indices return zero /
// false / NULL so the object getters can stay branch-free.

int floppy_get_type(const floppy_t *floppy); // FLOPPY_TYPE_IWM | _SWIM | _SWIM3 | _NEW_AGE
bool floppy_get_sel(const floppy_t *floppy); // VIA-driven head-select signal

int floppy_drive_track(const floppy_t *floppy, unsigned drive);
// The format the medium currently carries (floppy_format_t), or -1 if unknown.
int floppy_drive_format(const floppy_t *floppy, unsigned drive);
int floppy_drive_side(const floppy_t *floppy, unsigned drive);
bool floppy_drive_motor_on(const floppy_t *floppy, unsigned drive);
const char *floppy_drive_disk_path(const floppy_t *floppy, unsigned drive);
// Eject the disk in the given drive — clears the controller's image
// pointer, drops the cached track buffers. Returns true if a disk was
// removed, false if the drive was already empty / index invalid.
bool floppy_drive_eject(floppy_t *floppy, unsigned drive);

// Returns the disk image currently in the given drive (NULL when empty
// or index is out of range). Used by the SWIM IOP behavioural model to
// service block-level read/write/format requests issued by the host's
// .Sony driver through XmtMsg[2].
image_t *floppy_drive_image(const floppy_t *floppy, unsigned drive);

// === Controller-driven drive controls ======================================
//
// SWIM3 (PDM, TNT) and New Age (AV) own the drive's command protocol
// themselves — there are no IWM state lines to drive the head through — so
// their controller models move the head, spin the motor and latch the side
// directly.  Media, geometry and the object tree stay here; only these three
// pieces of drive state are written from outside.

// Move the head by `count` tracks, outward (towards 0) or inward; clamps at
// the 0 and NUM_TRACKS-1 stops the way a real drive's head does.  The
// controller paces the steps itself; no settle is modelled here.
void floppy_mech_step(floppy_t *floppy, unsigned drive, bool outward, int count);
// Spindle motor latch (the drive's motor-on / motor-off command).
void floppy_mech_set_motor(floppy_t *floppy, unsigned drive, bool on);
// Head-select latch.
void floppy_mech_set_side(floppy_t *floppy, unsigned drive, int side);

// The SWIM3 model's spellings of the same three (wMotorOn / wMotorOff
// strobes; the sense address that routes head 0 or 1).
void floppy_swim3_step(floppy_t *floppy, unsigned drive, bool outward, int count);
void floppy_swim3_set_motor(floppy_t *floppy, unsigned drive, bool on);
void floppy_swim3_set_side(floppy_t *floppy, unsigned drive, int side);

// The floppy controller's node in the machine's tree (its checkpoint block is keyed by
// the node's path, checkpoint_blocks.h).
struct object *floppy_object(floppy_t *self);
// The controller's register view, <floppy>.controller.
struct object *floppy_controller_object(floppy_t *floppy);

// The floppy controller as the build engine makes it (machine_build.h): the
// class of a controller of `type`, its chip and drive count.
typedef struct floppy_params {
    floppy_type_t type;
    int n_drives;
} floppy_params_t;
struct class_desc;
const struct class_desc *floppy_class_for(int type);
// The floppy module an object is the node of (one of floppy_class_for's
// classes), or NULL: how code that works on any model finds the machine's
// drives (machine_find_role_node("floppy_controller", n)).
struct object;
floppy_t *floppy_from_object(struct object *o);

// A floppy controller's operations as core asks them (class_desc_t.role_ops
// of a class with the role "floppy_controller"): put a disk in drive `drive`
// (0, or <0 when it cannot take one), and whether a disk is in it.  The
// caller has bounded `drive` by the machine's drive count.
struct image;
typedef struct floppy_role_ops {
    int (*insert)(void *self, int drive, struct image *disk);
    bool (*present)(void *self, int drive);
} floppy_role_ops_t;

#endif // FLOPPY_H
