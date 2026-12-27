// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// keyboard.h
// Public interface for Mac Plus keyboard emulation.

#ifndef KEYBOARD_H
#define KEYBOARD_H

// === Includes ===

#include "checkpoint.h"
#include "common.h"
#include "scc.h"
#include "scheduler.h"
#include "via.h"

#include <stdbool.h>

// === Type Definitions ===

// Represents a key press or release event
typedef enum { key_up, key_down } key_event_t;

struct keyboard;
typedef struct keyboard keyboard_t;

// === Lifecycle (Constructor / Destructor / Checkpoint) ===

// Creates and initializes a keyboard instance
keyboard_t *keyboard_init(struct scheduler *scheduler);
// Load a saved keyboard over one as built.
void keyboard_load(keyboard_t *keyboard, checkpoint_t *checkpoint);

// Frees resources associated with a keyboard instance
void keyboard_delete(keyboard_t *keyboard);

// Saves keyboard state to a checkpoint
void keyboard_checkpoint(keyboard_t *restrict keyboard, checkpoint_t *checkpoint);

// === Operations ===

// Receives a command byte from the Mac via VIA shift register
void keyboard_input(keyboard_t *keyboard, unsigned char val);

// Processes a key event from the host system
void keyboard_update(keyboard_t *keyboard, key_event_t event, int key);

// True while key transitions wait in the queue for the Mac to fetch
bool keyboard_input_pending(keyboard_t *keyboard);

// Put the keyboard in the machine's tree as `name` under `parent` (class
// m0110_keyboard); its checkpoint part is keyed by the node's path.
struct object;
struct object *keyboard_attach_object(struct object *node, keyboard_t *keyboard, struct object *parent,
                                      const char *name);

// The keyboard as the build engine makes it (machine_build.h); the board
// connects its output.
struct class_desc;
extern const struct class_desc keyboard_object_class;

// Each byte it clocks into the host's shift register (a pulse; on the Plus,
// into VIA1's: via_sr_in).
pulse_t *keyboard_data(keyboard_t *keyboard);

#endif // KEYBOARD_H
