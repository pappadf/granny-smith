// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// host_input.h
// The `machine.input` object (with its `keyboard` and `mouse`) and the paced
// typing behind it.
//
// This is a PER-MACHINE object, unlike the process-lifetime facade it
// replaces.  It has to be: keyboard.type paces its key transitions as
// scheduler events, and a scheduler event needs a source that is constructed
// with the machine, registered as an event type at construction so a
// checkpoint with keys in flight can restore, and forgotten in the machine's
// teardown.  The old facade had no such anchor, which is why type() reached
// past the machine into adb_t and so worked only on ADB Macs — the Plus and
// the Lisa, which have no adb_t, got "the machine has no keyboard".
//
// Nothing here is machine-specific.  Key identity is the ADB virtual keycode
// (machine_profile.h), so a paced transition carries a keycode and goes out
// through system_input_key like any other; the only per-machine number is how
// many key-transition bytes the machine's queue can hold before it starts
// dropping, which its input controller declares.
//
// The object is also the source of the mouse trace's event (debug_mac.c): it
// belongs to one machine.  The trace is a debugging aid, registered unsaved,
// so a checkpoint leaves it out.

#ifndef HOST_INPUT_H
#define HOST_INPUT_H

#include "common.h"

struct config;
struct scheduler;

typedef struct host_input host_input_t;

// The class of `machine.input`, a node the machine makes itself (for a dry
// run, which lists it with the objects it builds).
extern const struct class_desc host_input_class;

// Build this machine's `machine.input` node, with its `keyboard` and `mouse`
// children; the data of all three is the host_input_t.  Called once per
// machine from system_create, after the machine has built the scheduler.
host_input_t *host_input_init(struct config *cfg, struct scheduler *scheduler);

// Detach and destroy the nodes, and drop any typing still in flight.
void host_input_delete(host_input_t *hi);

// The debugger's mouse trace: the host input's (unsaved) event type
struct event_type *host_input_trace_event(host_input_t *hi);

// The `mouse` child of `input` (mouse_class.c), its data `hi`.
struct object;
struct object *host_mouse_attach(struct object *input, host_input_t *hi);

// Host-input actions, for HOST_MOUSE_*
#define HOST_MOUSE_MOVE 0
#define HOST_MOUSE_DOWN 1
#define HOST_MOUSE_UP   2

// Emits the `key` event on machine.input.keyboard (hi may be NULL)
void host_input_log_key(host_input_t *hi, int adb_code, bool down);

// Emits a mouse event on machine.input.mouse (hi may be NULL): a button's
// (HOST_MOUSE_DOWN/UP) `mouse` at the pointer's position, x and y ignored,
// or a HOST_MOUSE_MOVE's `move`, whose x, y are a delta when `relative`,
// else a position.  `mode` is the move's routing mode, recorded as given.
void host_input_log_mouse(host_input_t *hi, int action, int x, int y, const char *mode, bool relative);

// A keyboard-and-mouse controller that takes the host's input itself (the
// Lisa's COPS): class_desc_t.role_ops of a class with the role
// "input_controller", each operation called with the object's data and
// returning 0, or <0 when refused.  Key identity is the ADB raw keycode
// (0x00-0x7F), name resolution happening once above it; `key_raw` injects a
// byte in the controller's native encoding (NULL: it has none); `mode` is
// the cursor mode ("default" / "global" / ...).  `key_queue_bytes` is how
// many key-transition bytes its queue holds (keyboard.type costs itself
// against it; 0: the ADB default), and `label` / `doc` what a device list
// calls the machine's `input` node.  A Macintosh has no such object: its
// keyboard and mouse are reached by their own roles.
typedef struct host_input_ops {
    int (*key)(void *self, int adb_code, bool down);
    int (*key_raw)(void *self, uint8_t byte);
    int (*mouse_move)(void *self, int x, int y, const char *mode);
    int (*mouse_button)(void *self, bool down, const char *mode);
    int key_queue_bytes;
    const char *label;
    const char *doc;
} host_input_ops_t;

// The running machine's input controller and its data (*self), or NULL.
const host_input_ops_t *system_input_controller(void **self);

#endif // HOST_INPUT_H
