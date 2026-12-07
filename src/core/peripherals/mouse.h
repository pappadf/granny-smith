// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// mouse.h
// Public interface for Mac Plus mouse emulation.

#ifndef MOUSE_H
#define MOUSE_H

// === Includes ===
#include "checkpoint.h"
#include "common.h"
#include "debug_mac.h" // mouse_route_t
#include "scc.h"
#include "via.h"

#include <stdbool.h>

// === Forward Declarations ===
struct scheduler;

// === Type Definitions ===
struct mouse;
typedef struct mouse mouse_t;

// === Lifecycle (Constructor / Destructor / Checkpoint) ===

mouse_t *mouse_init(struct scheduler *scheduler);
// Load a saved mouse over one as built.
void mouse_load(mouse_t *mouse, checkpoint_t *checkpoint);

void mouse_delete(mouse_t *mouse);

void mouse_checkpoint(mouse_t *restrict mouse, checkpoint_t *checkpoint);

// === Operations ===

void mouse_update(mouse_t *restrict mouse, bool button, int dx, int dy);

// Injects movement deltas without changing the current button state
void mouse_move(mouse_t *restrict mouse, int dx, int dy);

// True while motion counts are still being played out to the guest, or a
// button level is still inside its hold (or queued behind one)
bool mouse_input_pending(const mouse_t *mouse);

// === Routing mode ===========================================================
//
// The one parser for the mouse.move / mouse.click `mode` argument, shared
// across the machine boundary: the object methods in mouse.c validate with
// it, and the machine side (system.c's system_input_mouse_*) decode with it.  It used to
// exist twice, and the copies had already drifted apart in what they accepted.
//
//   "default" (or empty/NULL) -> MOUSE_ROUTE_DEFAULT  the machine's usual
//                                path -- NOT the same operation everywhere:
//                                on a Mac, x/y is an absolute Toolbox cursor
//                                target; on a Lisa, x/y are deltas
//   "relative" / "hw"         -> MOUSE_ROUTE_HW  x/y are hardware deltas, no
//                                Toolbox help, on EVERY machine -- the
//                                operation a host with a relative pointer
//                                (a pointer lock) uses
//   "global"                  -> MOUSE_ROUTE_GLOBAL  absolute screen
//                                position (warp)
//   "aux"                     -> MOUSE_ROUTE_AUX  A/UX MAE routing
//
// Returns MOUSE_ROUTE_INVALID for anything else, which callers report as a
// bad argument.
mouse_route_t input_mouse_mode_parse(const char *mode);

// === Delta clamping =========================================================
//
// Clamp one mouse-axis delta to a bus's report range and return what did not
// fit, so the caller can carry it into the next report.  Carrying is the
// hardware-plausible model on every bus: a real mouse's counter keeps counting
// between reports, so motion that overflows one report is not lost, it is
// merely late.
//
// The LIMITS genuinely differ and must stay parameters:
//   ADB  Register 0 packs each axis into 7 bits, so -64..+63
//        (Guide 2e Table 8-4, "ADB transceiver register 0 in the Apple
//        Standard Mouse" -- bits 14-8 Y, bits 6-0 X, two's complement)
//   COPS reports a full signed byte, clamped to -127..+127 (lisa.md §11.4)
//
// Before this existed, adb.c carried the remainder and cops.c discarded it,
// which meant a large synthetic `mouse.move` silently lost distance on the
// Lisa.
static inline int input_clamp_delta(int delta, int lo, int hi, int *remaining) {
    int clamped = delta;
    if (clamped > hi)
        clamped = hi;
    if (clamped < lo)
        clamped = lo;
    if (remaining)
        *remaining = delta - clamped;
    return clamped;
}

// Put the mouse in the machine's tree as `name` under `parent` (class
// quadrature_mouse); its checkpoint part is keyed by the node's path.
struct object;
struct object *mouse_attach_object(mouse_t *mouse, struct object *parent, const char *name);

// The quadrature mouse as the build engine makes it (machine_build.h); the
// board connects its outputs.
struct class_desc;
extern const struct class_desc mouse_object_class;

// Its outputs, each driven on every edge: X1 and Y1 (on the Plus, the SCC's
// DCD A and DCD B: scc_dcd_in), the quadrature bits X2 and Y2 (VIA1 PB4 and
// PB5) and /SW, the button, low while pressed (VIA1 PB3).
line_t *mouse_x1(mouse_t *m);
line_t *mouse_y1(mouse_t *m);
line_t *mouse_x2(mouse_t *m);
line_t *mouse_y2(mouse_t *m);
line_t *mouse_sw(mouse_t *m);

#endif // MOUSE_H
