// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// mouse.h
// Public interface for Mac Plus mouse emulation.

#ifndef MOUSE_H
#define MOUSE_H

// === Includes ===
#include "checkpoint.h"
#include "common.h"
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

// Put the mouse in the machine's tree as `name` under `parent` (class
// quadrature_mouse); its checkpoint part is keyed by the node's path.
struct object;
struct object *mouse_attach_object(struct object *node, mouse_t *mouse, struct object *parent, const char *name);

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
