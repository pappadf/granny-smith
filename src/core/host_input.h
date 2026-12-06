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
// past the substrate into adb_t and so worked only on ADB Macs — the Plus and
// the Lisa, which have no adb_t, got "the machine has no keyboard".
//
// Nothing here is machine-specific.  Key identity is the ADB virtual keycode
// (machine_profile.h), so a paced transition carries a keycode and goes out
// through system_input_key like any other; the only per-machine number is how
// many key-transition bytes the machine's queue can hold before it starts
// dropping, which the substrate declares.
//
// The object is also the source of the mouse trace's event (debug_mac.c), for
// the same reason: it belongs to one machine, and a checkpoint taken with it
// running must restore it.

#ifndef HOST_INPUT_H
#define HOST_INPUT_H

#include "common.h"

struct config;
struct scheduler;

typedef struct host_input host_input_t;

// Build this machine's `machine.input` node, with its `keyboard` and `mouse`
// children; the data of all three is the host_input_t.  Called once per
// machine from system_create, after the substrate has built the scheduler.
host_input_t *host_input_init(struct config *cfg, struct scheduler *scheduler);

// Detach and destroy the nodes, and drop any typing still in flight.
void host_input_delete(host_input_t *hi);

// The debugger's mouse trace: the host input's (unsaved) event type
struct event_type *host_input_trace_event(host_input_t *hi);

// The `mouse` child of `input` (mouse_class.c), its data `hi`.
struct object;
struct object *host_mouse_attach(struct object *input, host_input_t *hi);

#endif // HOST_INPUT_H
