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
// The object is also the source of the mouse trace's event (host_mouse.c): it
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

// How a mouse.move / mouse.click reaches the guest (the `mode` argument,
// parsed by input_mouse_mode_parse in host_mouse.c).
typedef enum mouse_route {
    MOUSE_ROUTE_INVALID = 0, // not a mode (the parser's "bad argument")
    MOUSE_ROUTE_DEFAULT, // per-platform best route
    MOUSE_ROUTE_GLOBAL, // Mac OS Toolbox low-memory globals (MTemp, MBState)
    MOUSE_ROUTE_HW, // hardware: raw quadrature / ADB delta, VIA PB3 / ADB button
    MOUSE_ROUTE_AUX, // A/UX MAE: physical-page writes through the cached user CRP
} mouse_route_t;

// Set a Macintosh's mouse position by the given route (host_mouse.c).
// Returns 0 on success, a negative errno if the memory system isn't initialised or the
// route could not deliver the position (the reason is printed).
int host_mouse_move_route(long x, long y, mouse_route_t route);

// Inject a Macintosh mouse button event by the given route.  GLOBAL writes
// MBState directly; every other route (AUX included: the button has no
// per-process copy to target) goes through the ADB/VIA PB3 hardware path.
void host_mouse_button_route(bool button_down, mouse_route_t route);

// The mouse trace's 1 Hz sample: a scheduler event callback whose source is
// the machine's host_input object and whose payload is the trace's state.
void host_mouse_trace_tick(void *source, uint64_t data);

// Toggle the 1 Hz mouse-position trace on the machine `hi` belongs to.
void host_mouse_set_trace(host_input_t *hi, bool enabled);

// The `mouse` child of `input` (host_mouse.c), its data `hi`.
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

// === Routing mode ===========================================================
//
// The one parser for the mouse.move / mouse.click `mode` argument, shared
// across the machine boundary: the object methods in host_mouse.c validate
// with it, and the machine side (system.c's system_input_mouse_*) decode with
// it, so both accept the same things.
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
//   COPS reports a full signed byte, clamped to -127..+127 (lisa.md §10.4)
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

// === Host input to the running machine (host_input.c) ===
#include "keyboard.h" // key_event_t

// System-level input wrappers (route to appropriate device models)
// Note: system_keyboard_update requires keyboard.h to be included for key_event_t
void system_mouse_update(bool button, int dx, int dy);
// True while host mouse input still waits for the guest to take it
bool system_mouse_input_pending(void);
// True while key transitions still wait in the machine's keyboard queue
bool system_keyboard_input_pending(void);
// True while an ADB keyboard holds a transition the host has not read
// (keyboard.type's pacing; false on non-ADB machines)
bool system_keyboard_report_waiting(void);
// True while a key of an ADB keyboard is held down (false on other machines)
bool system_keyboard_key_held(void);
bool system_mouse_move(int dx, int dy);
bool system_mouse_pending_adb(int *dx, int *dy);
void system_keyboard_update(key_event_t event, int key);

// Host-input dispatch to what carries it on the machine (a Mac's ADB or
// M0110A by their roles, the Lisa's COPS as its input controller).  Each returns 0 when the machine took the request
// and a negative errno when it refused it (a key its keyboard has not got, a bad mouse mode) or no machine is running.
// `adb_code` is an ADB raw keycode (0x00-0x7F) -- the model's universal key identity, see machine_profile.h.  Resolve
// names with host_keymap_name_to_adb (host_keys.h) before calling.
int system_input_key(int adb_code, bool down);
// This machine's own keyboard wire byte; -1 if the machine has no raw form.
int system_input_key_raw(uint8_t byte);
int system_input_mouse_move(int x, int y, const char *mode);
int system_input_mouse_button(bool down, const char *mode);

#endif // HOST_INPUT_H
