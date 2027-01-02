// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// host_input.c -- see host_input.h.

#include "host_input.h"

#include "adb.h"
#include "debug.h"
#include "debug_mac.h"
#include "host_keys.h"
#include "keyboard.h"
#include "log.h"
#include "machine_profile.h"
#include "mouse.h"
#include "object.h"
#include "object_order.h"
#include "scheduler.h"
#include "system.h"
#include "system_internal.h"
#include "value.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_CLASS(host_input);
LOG_GATE(host_keyboard)
LOG_GATE(host_mouse)

// Host input as markers on the timeline: what the user (or a script) did,
// before the machine's controller turns it into wire traffic.  A key by its
// name; a button where the pointer is (the guest's cursor under Mac OS, else
// where the host's absolute moves put it); a move where it takes the pointer
// and by how much.  `known` is false when the position could not be had:
// x and y are then 0.
static const char *const k_key_actions[] = {"up", "down", NULL};
LOG_EVENT_EX(key_ev, host_keyboard, 2, "key", LOG_INSTANT, (.doc = "A host key went down or up"), "key {name} {action}",
             F_X8(code), F_STR(name), F_ENUM(action, k_key_actions))
static const char *const k_mouse_actions[] = {"move", "down", "up", NULL};
static const char *const k_mouse_buttons[] = {"left", NULL};
LOG_EVENT_EX(mouse_ev, host_mouse, 2, "mouse", LOG_INSTANT,
             (.doc = "The host mouse's button went down or up, at the pointer's position"),
             "mouse {action} at {x},{y} ({button})", F_ENUM(action, k_mouse_actions), F_ENUM(button, k_mouse_buttons),
             F_I32(x), F_I32(y), F_BOOL(known), F_STR(mode))
LOG_EVENT_EX(move_ev, host_mouse, 3, "move", LOG_INSTANT,
             (.doc = "The host mouse moved: where to (an absolute move's target, or a relative one's start plus its "
                     "delta, before the guest's acceleration) and by how much"),
             "mouse move to {x},{y} by {dx},{dy} ({mode})", F_I32(x), F_I32(y), F_I32(dx), F_I32(dy), F_BOOL(known),
             F_STR(mode))

// Spacing between the key events keyboard.type() queues, in nanoseconds:
// the least time between two transitions.  On an ADB machine that is not
// all -- see KEY_TYPE_RECHECK.
#define KEY_TYPE_SPACING ((uint64_t)4 * 1000 * 1000)

// An ADB keyboard's register 0 holds two key transitions, so a report
// carries two whenever both happened within one poll period (11 ms by
// default under Cuda, Egret and the transceivers' auto-poll; whatever the
// host chooses otherwise).  A typist never releases Shift and presses the
// next key that close together, and some guests rely on it: Windows NT's
// ADB path and the Network Server Diagnostic Utility act on the first
// transition of a report only.  At 4 ms the line also ran ahead of the
// polls (three transitions per poll, two per report), so what a report
// carried depended on the poll phase.  So a typed transition that comes
// due while the keyboard still holds one the host has not read waits, and
// the rest of the line waits with it, rechecking this often: each typed
// transition gets a report of its own, whatever the poll rate.  (Machines whose keyboard
// sends one byte per transition -- the Plus, the Lisa -- are not held.)
#define KEY_TYPE_RECHECK ((uint64_t)1 * 1000 * 1000)

// The default key-queue budget, in key-transition bytes: the ADB ring and the
// Plus's M0110A queue are both 128 and a character costs two of them (four
// when shifted), so a refused line is one that could not have survived the
// ring's drop-oldest overflow anyway.  An input controller with a smaller queue says
// so -- the Lisa's COPS FIFO is 32.
#define KEY_QUEUE_BYTES_DEFAULT 96

// The ADB raw keycode for Shift.
#define KEY_SHIFT 0x38

struct host_input {
    struct config *cfg;
    struct scheduler *sched;
    sched_event_t ev_typed, ev_trace; // its event types (scheduler handles)
    int budget; // key-transition bytes this machine's queue holds
    struct object *node; // machine.input; its children keyboard and mouse
    struct object *keyboard, *mouse; // the children, the input events' sources
    int mouse_x, mouse_y; // the host pointer's position as the moves gave it, for button records
    bool mouse_known; // whether mouse_x/mouse_y are a position (an absolute move gave one)
};

// A keyboard.type() key transition coming due.  The payload is an ADB
// keycode and a direction bit, which is all a transition is, since key
// identity is machine-independent (machine_profile.h).
static void host_typed_key(void *source, uint64_t data) {
    host_input_t *hi = (host_input_t *)source;
    if (hi && hi->sched && system_keyboard_report_waiting()) {
        // The previous report is unread: hold this transition and the rest
        // of the line back (KEY_TYPE_RECHECK), keeping their spacing
        scheduler_delay_events(hi->sched, hi->ev_typed, KEY_TYPE_RECHECK);
        scheduler_new_cpu_event(hi->sched, hi->ev_typed, data, 0, KEY_TYPE_RECHECK);
        return;
    }
    system_input_key((int)((data >> 1) & 0x7F), (data & 1u) != 0);
}

static host_input_t *hi_from(struct object *self) {
    return (host_input_t *)object_data(self);
}

// === Object-model class descriptor =========================================
//
// `keyboard.press(key)` — a key-down, then its key-up paced like
// keyboard.type's transitions (keyboard_method_press). The arg is either a string name ("return", "space",
// "esc", "f8", a-z, 0-9 …) resolved by host_keymap_name_to_adb, or an
// integer ADB raw keycode (0x00–0x7F).

// Shared arg decode for press/down/up: a key NAME or an ADB raw keycode.
// Both resolve to an ADB keycode here, once, because that is the model's
// universal key identity -- see machine_profile.h's input_key.  Families
// never see a name, and an integer means the same key on every machine
// (`keyboard.press 0xC8` is an ADB keycode on a Lisa too).  The wire form
// has its own method (`keyboard.raw`).
static int keyboard_arg_keycode(const value_t *arg) {
    if (arg->kind == VK_STRING)
        return arg->s ? host_keymap_name_to_adb(arg->s) : -1;
    if (arg->kind == VK_INT || arg->kind == VK_UINT) {
        long long raw = (arg->kind == VK_INT) ? (long long)arg->i : (long long)arg->u;
        return (raw >= 0 && raw <= 0x7F) ? (int)raw : -1;
    }
    return -EINVAL;
}

// How the key was spelled, for an error message.
static const char *keyboard_arg_text(const value_t *arg, char *buf, size_t size) {
    if (arg->kind == VK_STRING)
        return arg->s ? arg->s : "";
    if (arg->kind == VK_INT || arg->kind == VK_UINT) {
        long long raw = (arg->kind == VK_INT) ? (long long)arg->i : (long long)arg->u;
        snprintf(buf, size, "0x%02llx", raw);
        return buf;
    }
    return "?";
}

static value_t keyboard_method_press(struct object *self, const member_t *m, int argc, const value_t *argv) {
    (void)m;
    (void)argc;
    char buf[8];
    const char *as_written = keyboard_arg_text(&argv[0], buf, sizeof(buf));
    int code = keyboard_arg_keycode(&argv[0]);
    if (code < 0)
        return val_err("keyboard.press: unknown key '%s'", as_written);
    host_input_t *hi = hi_from(self);

    // A tap: the key goes down and comes up one transition apart, paced like
    // keyboard.type -- KEY_TYPE_SPACING later, and on ADB not before the
    // report carrying the key-down has been read (host_typed_key), so the
    // two are separate reports, as a person's tap is.  Behind typing still
    // in flight, both wait their turn.  Through the machine
    // (system_input_key): the keyboard / Toolbox path on a Mac, the COPS on
    // a Lisa.
    uint64_t now = hi && hi->sched ? (uint64_t)scheduler_time_ns(hi->sched) : 0;
    uint64_t pending = hi && hi->sched ? (uint64_t)scheduler_last_event_ns(hi->sched, hi->ev_typed) : 0;
    if (hi && hi->sched && pending > now) {
        uint64_t at = pending + KEY_TYPE_SPACING;
        scheduler_new_cpu_event(hi->sched, hi->ev_typed, ((uint64_t)code << 1) | 1u, 0, at - now);
        scheduler_new_cpu_event(hi->sched, hi->ev_typed, (uint64_t)code << 1, 0, at + KEY_TYPE_SPACING - now);
        LOG(3, "keyboard.press: key=%s adb=0x%02X (behind typing in flight)", as_written, code);
        return val_none();
    }
    // Nothing in flight: the key goes down now.  A negative result means
    // this KEYBOARD has no such key, which is a different thing from an
    // unknown name: the Lisa has no Control key and no function keys.
    if (system_input_key(code, true) < 0)
        return val_err("keyboard.press: this machine's keyboard has no '%s' key", as_written);
    if (hi && hi->sched)
        scheduler_new_cpu_event(hi->sched, hi->ev_typed, (uint64_t)code << 1, 0, KEY_TYPE_SPACING);
    else
        system_input_key(code, false); // no clock to pace by
    LOG(3, "keyboard.press: key=%s adb=0x%02X", as_written, code);
    return val_none();
}

// `keyboard.down(key)` / `keyboard.up(key)` — the two halves of press, for
// chords that hold a modifier across another key (e.g. Shift+/ to type '?').
static value_t keyboard_half(const value_t *arg, bool down, const char *what) {
    char buf[8];
    const char *as_written = keyboard_arg_text(arg, buf, sizeof(buf));
    int code = keyboard_arg_keycode(arg);
    if (code < 0)
        return val_err("keyboard.%s: unknown key '%s'", what, as_written);
    if (system_input_key(code, down) < 0)
        return val_err("keyboard.%s: this machine's keyboard has no '%s' key", what, as_written);
    LOG(3, "keyboard.%s: key=%s adb=0x%02X", what, as_written, code);
    return val_none();
}

static value_t keyboard_method_down(struct object *self, const member_t *m, int argc, const value_t *argv) {
    (void)self;
    (void)m;
    (void)argc;
    return keyboard_half(&argv[0], true, "down");
}

static value_t keyboard_method_up(struct object *self, const member_t *m, int argc, const value_t *argv) {
    (void)self;
    (void)m;
    (void)argc;
    return keyboard_half(&argv[0], false, "up");
}

// `keyboard.raw(byte)` — inject one byte in the machine's own keyboard
// encoding, direction bit and all.  Deliberately not portable: it is for
// tests that drive a keyboard wire rather than press a key.  The Lisa's COPS
// carries down/up in bit 7, so `raw 0xC8` is "$48 down" and `raw 0x48` is
// "$48 up"; no Mac implements this and the error says so.
static value_t keyboard_method_raw(struct object *self, const member_t *m, int argc, const value_t *argv) {
    (void)self;
    (void)m;
    (void)argc;
    if (argv[0].kind != VK_INT && argv[0].kind != VK_UINT)
        return val_err("keyboard.raw: expected a byte");
    long long raw = (argv[0].kind == VK_INT) ? (long long)argv[0].i : (long long)argv[0].u;
    if (raw < 0 || raw > 0xFF)
        return val_err("keyboard.raw: 0x%llx is not a byte", raw);
    if (system_input_key_raw((uint8_t)raw) < 0)
        return val_err("keyboard.raw: this machine has no raw keyboard encoding — use press/down/up with a key name");
    LOG(3, "keyboard.raw: 0x%02llX", raw);
    return val_none();
}

// `keyboard.type(text)` — tap the keys that produce `text` on a US layout,
// holding Shift for the characters that need it.  Newline and tab in the
// string type Return and Tab, so a whole command line ends itself.
//
// The transitions are paced in guest time (KEY_TYPE_SPACING apart, and on
// ADB no closer than one report each -- KEY_TYPE_RECHECK), but a
// guest that stops taking keys -- busy, or not reading the keyboard yet --
// leaves everything in flight to pile up in the machine's keyboard queue,
// whose drop-oldest overflow would silently lose the line's head.  So what
// may be in flight is bounded by that queue: this line's transitions plus
// those a previous call still has scheduled.  Rather than let a test type
// into a void, cost the line first and refuse one that could not be
// delivered — callers type a line at a time and let the guest take it
// (`pending`).
//
// The budget is per machine.  It was one constant sized for the 128-byte ADB
// ring, which was harmless while type() could only reach an ADB Mac; the
// Lisa's COPS FIFO is 32 bytes, so the same line that is fine on a Quadra
// overflows there.
static value_t keyboard_method_type(struct object *self, const member_t *m, int argc, const value_t *argv) {
    (void)m;
    (void)argc;
    host_input_t *hi = hi_from(self);
    if (!hi || !hi->sched)
        return val_err("keyboard.type: the machine has no keyboard");
    if (argv[0].kind != VK_STRING || !argv[0].s)
        return val_err("keyboard.type: text must be a string");
    const char *text = argv[0].s;

    // Cost the line before typing any of it: a partially typed command is
    // worse than a refused one.
    size_t cost = 0;
    for (const char *p = text; *p; p++) {
        bool shift = false;
        if (host_keymap_ascii_to_adb(*p, &shift) < 0)
            return val_err("keyboard.type: no US-layout key types '%c' (0x%02x)", *p, (unsigned char)*p);
        cost += shift ? 4 : 2;
    }
    int in_flight = scheduler_count_events(hi->sched, hi->ev_typed);
    if (in_flight > 0)
        cost += (size_t)in_flight * 2; // two bytes per transition, as costed above
    if (cost > (size_t)hi->budget)
        return val_err("keyboard.type: %zu bytes of key events (with those still in flight) exceeds the %d this "
                       "machine's keyboard queue can hold — type fewer characters per call, or wait for `pending`",
                       cost, hi->budget);

    // Pace the transitions in guest time, continuing after whatever a
    // previous call left in flight so a line typed in pieces still arrives
    // one transition at a time.  The queue is the record of that -- see
    // scheduler_last_event_ns -- rather than a shadow copy of it.
    //
    // The first transition lands one spacing out, never "now": a zero delay
    // is not a schedulable event.
    uint64_t now = (uint64_t)scheduler_time_ns(hi->sched);
    uint64_t pending = (uint64_t)scheduler_last_event_ns(hi->sched, hi->ev_typed);
    uint64_t at = (pending > now) ? pending + KEY_TYPE_SPACING : now + KEY_TYPE_SPACING;

    uint64_t typed = 0;
    for (const char *p = text; *p; p++) {
        bool shift = false;
        int code = host_keymap_ascii_to_adb(*p, &shift);
        // data: bit 0 = down, bits 7:1 = the ADB keycode
        if (shift) {
            scheduler_new_cpu_event(hi->sched, hi->ev_typed, (KEY_SHIFT << 1) | 1u, 0, at - now);
            at += KEY_TYPE_SPACING;
        }
        scheduler_new_cpu_event(hi->sched, hi->ev_typed, ((uint64_t)code << 1) | 1u, 0, at - now);
        at += KEY_TYPE_SPACING;
        scheduler_new_cpu_event(hi->sched, hi->ev_typed, (uint64_t)code << 1, 0, at - now);
        at += KEY_TYPE_SPACING;
        if (shift) {
            scheduler_new_cpu_event(hi->sched, hi->ev_typed, KEY_SHIFT << 1, 0, at - now);
            at += KEY_TYPE_SPACING;
        }
        typed++;
    }
    LOG_OBJ(hi->node, 3, "keyboard.type: %llu character(s), paced to %llu ns", (unsigned long long)typed,
            (unsigned long long)at);
    return val_uint(8, typed);
}

// `pending`: typing the guest has not taken yet -- transitions keyboard.type
// still has scheduled, or ones waiting in the keyboard's queue.  Poll it to
// wait for typed text to land instead of guessing a budget.
static DEF_GETTER(keyboard_attr_pending) {
    host_input_t *hi = hi_from(self);
    if (!hi || !hi->sched)
        return val_err("keyboard.pending: the machine has no keyboard");
    return val_bool(has_event(hi->sched, hi->ev_typed) || system_keyboard_input_pending());
}

static const arg_decl_t keyboard_raw_args[] = {
    {.name = "byte", .kind = VK_UINT, .doc = "Raw keyboard byte in the machine's own encoding"},
};

static const arg_decl_t keyboard_type_args[] = {
    {.name = "text", .kind = VK_STRING, .doc = "Text to type; newline types Return, tab types Tab"},
};

static const arg_decl_t keyboard_press_args[] = {
    // VK_ANY: body accepts either a name string or a numeric ADB keycode.
    {.name = "key",
     .kind = VK_ANY,
     .validation_flags = OBJ_ARG_POLY,
     .doc = "Key name (\"return\"/\"esc\"/\"a\"/...) or ADB keycode int"},
};

static const member_t keyboard_members[] = {
    {.kind = MK_ATTR,
     .name = "pending",
     .doc = "True while typed keys wait for the guest: still scheduled by type, or in the keyboard's queue",
     .attr = {.type = VK_BOOL, .get = keyboard_attr_pending}},
    {.kind = MK_METHOD,
     .name = "press",
     .doc = "Tap a key on the emulated keyboard: down, then up one transition later (paced like type)",
     .method = {.args = keyboard_press_args, .nargs = 1, .result = VK_NONE, .fn = keyboard_method_press}},
    {.kind = MK_METHOD,
     .name = "down",
     .doc = "Hold a key down on the emulated keyboard (pair with up)",
     .method = {.args = keyboard_press_args, .nargs = 1, .result = VK_NONE, .fn = keyboard_method_down}},
    {.kind = MK_METHOD,
     .name = "up",
     .doc = "Release a key held by down",
     .method = {.args = keyboard_press_args, .nargs = 1, .result = VK_NONE, .fn = keyboard_method_up}},
    {.kind = MK_METHOD,
     .name = "type",
     .doc = "Type a short line of text (US layout; newline = Return)",
     .method = {.args = keyboard_type_args, .nargs = 1, .result = VK_UINT, .fn = keyboard_method_type}},
    {.kind = MK_METHOD,
     .name = "raw",
     .flags = M_CAT_ADVANCED,
     .doc = "Inject one byte in this machine's own keyboard encoding (Lisa COPS only)",
     .method = {.args = keyboard_raw_args, .nargs = 1, .result = VK_NONE, .fn = keyboard_method_raw}},
};

static const class_desc_t keyboard_class = {
    .name = "host_keyboard",
    .doc = "The host keyboard as the guest sees it: press, hold, release and type keys",
    .members = keyboard_members,
    .n_members = sizeof(keyboard_members) / sizeof(keyboard_members[0]),
};

// === The `machine.input` node ================================================
//
// It injects the host's keys and mouse movement into whatever carries them on
// this machine, and groups the two as named children.  `keyboard.press` and
// `mouse.move` route through the machine (system_input_*), so on a Mac Plus they
// reach the VIA shift-register keyboard and the quadrature mouse, and on a
// Lisa the COPS.  The emulated devices are elsewhere: an ADB bus under its
// transceiver or companion, the Plus's under machine.board.
//
// What the node SHOWS is another matter: its label and doc are what a device
// list prints, and a device list is read as what the machine contains.  So
// they follow the machine: "ADB" only where there is an ADB bus, the
// input controller's own name for its keyboard-and-mouse hardware where it gives one
// (the Lisa's COPS), and the neutral default below everywhere else.
#define INPUT_NODE_LABEL "Keyboard & Mouse"
#define INPUT_NODE_DOC   "Keyboard and mouse: the host's input, injected into whatever carries them on this machine"

// Typed keys are the guest's (saved); the debugger's mouse trace is not
static const event_decl_t host_input_events[] = {
    {"typed", true },
    {"trace", false},
    {NULL,    false}
};

const class_desc_t host_input_class = {
    .events = host_input_events,
    .name = "host_input",
    .doc = INPUT_NODE_DOC,
};

// Build the node and its two children (the caller has set hi->cfg).
static void input_nodes_new(host_input_t *hi) {
    void *ctl = NULL;
    const host_input_ops_t *ops = system_input_controller(&ctl);
    const char *label = INPUT_NODE_LABEL, *doc = INPUT_NODE_DOC;
    if (machine_find_role_node("adb", 0)) {
        label = "ADB";
        doc = "Apple Desktop Bus: keyboard and mouse";
    } else if (ops && ops->label) {
        label = ops->label;
        doc = ops->doc ? ops->doc : doc;
    }
    hi->node = object_attach_new(machine_object(), &host_input_class, hi, "input", label, OBJ_ORDER_ADB);
    if (!hi->node)
        return;
    object_set_doc(hi->node, doc);
    hi->keyboard = object_attach_new(hi->node, &keyboard_class, hi, "keyboard", "Keyboard", 10);
    hi->mouse = host_mouse_attach(hi->node, hi);
}

// === Per-machine lifecycle ==================================================

host_input_t *host_input_init(struct config *cfg, struct scheduler *scheduler) {
    if (!cfg)
        return NULL;
    host_input_t *hi = (host_input_t *)calloc(1, sizeof(*hi));
    if (!hi)
        return NULL;
    hi->cfg = cfg;
    hi->sched = scheduler;

    void *ctl = NULL;
    const host_input_ops_t *ops = system_input_controller(&ctl);
    int declared = ops ? ops->key_queue_bytes : 0;
    hi->budget = declared > 0 ? declared : KEY_QUEUE_BYTES_DEFAULT;

    // Registered at construction, so a checkpoint taken with typing in flight
    // binds its saved events back to this callback (the event queue is
    // restored after the whole machine is built).
    // The mouse trace (host_mouse.c) is this machine's too, but a debugging
    // aid, not machine state: it is registered unsaved, so a checkpoint
    // leaves it out and a restored machine runs without it.
    if (hi->sched) {
        hi->ev_typed = scheduler_new_event_type(hi->sched, hi, "typed", &host_typed_key);
        hi->ev_trace = scheduler_new_unsaved_event_type(hi->sched, hi, "trace", &host_mouse_trace_tick);
    }

    // instance_data is the host_input_t: these nodes are per machine, and
    // that is what makes the scheduler source above legitimate (a saved
    // event names it by the `input` node's path).
    input_nodes_new(hi);
    LOG_OBJ(hi->node, 2, "input object ready (queue budget %d bytes)", hi->budget);
    return hi;
}

struct event_type *host_input_trace_event(host_input_t *hi) {
    return hi ? hi->ev_trace : NULL;
}

void host_input_delete(host_input_t *hi) {
    if (!hi)
        return;
    object_destroy(&hi->node);
    // Typing still in flight dies with the machine it was aimed at.
    if (hi->sched)
        scheduler_forget_source(hi->sched, hi);
    free(hi);
}

void host_input_log_key(host_input_t *hi, int adb_code, bool down) {
    if (!hi || !log_event_on(&key_ev))
        return;
    char name[24];
    log_event(&key_ev, hi->keyboard, (unsigned)adb_code, host_keymap_adb_to_name(adb_code, name, sizeof name),
              (unsigned)down);
}

// Where the pointer is now: the guest's cursor under Mac OS, else where the
// host's moves put it.  False when neither is known.
static bool host_pointer(host_input_t *hi, int *x, int *y) {
    if (debug_mac_cursor(x, y))
        return true;
    *x = hi->mouse_x;
    *y = hi->mouse_y;
    return hi->mouse_known;
}

void host_input_log_mouse(host_input_t *hi, int action, int x, int y, const char *mode, bool relative) {
    if (!hi)
        return;
    const char *m = mode ? mode : "";
    if (action != HOST_MOUSE_MOVE) {
        // A button has no position of its own: it acts where the pointer is
        if (!log_event_on(&mouse_ev))
            return;
        int px = 0, py = 0;
        bool known = host_pointer(hi, &px, &py);
        log_event(&mouse_ev, hi->mouse, (unsigned)action, 0u, known ? px : 0, known ? py : 0, (int)known, m);
        return;
    }
    // The record: the pointer before the move (the guest's cursor where
    // known -- memory reads, so only when the record is wanted), and after.
    bool record = log_event_on(&move_ev);
    int from_x = 0, from_y = 0, to_x = 0, to_y = 0, dx = 0, dy = 0;
    bool known = false;
    if (record) {
        bool from_known = host_pointer(hi, &from_x, &from_y);
        if (relative) {
            dx = x;
            dy = y;
            known = from_known;
            to_x = from_x + dx;
            to_y = from_y + dy;
        } else {
            to_x = x;
            to_y = y;
            known = true;
            dx = from_known ? x - from_x : 0;
            dy = from_known ? y - from_y : 0;
        }
    }
    // The host's own position follows its moves alone, whether or not the
    // move is recorded: an absolute move sets it, a relative one moves it
    // when it is known.
    if (!relative) {
        hi->mouse_x = x;
        hi->mouse_y = y;
        hi->mouse_known = true;
    } else if (hi->mouse_known) {
        hi->mouse_x += x;
        hi->mouse_y += y;
    }
    if (record)
        log_event(&move_ev, hi->mouse, known ? to_x : 0, known ? to_y : 0, dx, dy, (int)known, m);
}

// === Host input to the running machine =======================================
//
// Where the host's keyboard and mouse reach the machine: its ADB bus, the
// compact boards' M0110 keyboard and quadrature mouse, or an input controller
// that takes host input itself (the Lisa's COPS).

// The running machine's input devices, found by role: its ADB bus, else the
// quadrature mouse and the M0110 keyboard of a compact PAL board.  None on a
// Lisa (its COPS takes host input itself: system_input_controller).  These
// lookups are reached while the machine is built (host_input_init asks what
// carries its input), so they read it with system_running().
static adb_t *input_adb(void) {
    return system_running() ? machine_find_role("adb", 0) : NULL;
}
static mouse_t *input_mouse(void) {
    return system_running() ? machine_find_role("mouse", 0) : NULL;
}
static keyboard_t *input_keyboard(void) {
    return system_running() ? machine_find_role("keyboard", 0) : NULL;
}

// System-level mouse input wrapper: routes input to appropriate mouse device model
void system_mouse_update(bool button, int dx, int dy) {
    adb_t *adb = input_adb();
    mouse_t *mouse = adb ? NULL : input_mouse();
    if (adb)
        adb_mouse_event(adb, button, dx, dy);
    else if (mouse)
        mouse_update(mouse, button, dx, dy);
}

// True while key transitions still wait in the machine's keyboard queue (ADB
// keyboard or the Plus's M0110A); the Lisa's COPS FIFO is not covered.
bool system_keyboard_input_pending(void) {
    adb_t *adb = input_adb();
    if (adb)
        return adb_keyboard_input_pending(adb);
    keyboard_t *keyboard = input_keyboard();
    return keyboard && keyboard_input_pending(keyboard);
}

// True while an ADB keyboard holds a key transition the host has not read
// yet (a prepared Talk R0 reply included).  Only ADB reports carry two
// transitions; the Plus's M0110A and the Lisa's COPS send one byte per
// transition, so they answer false.
bool system_keyboard_report_waiting(void) {
    adb_t *adb = input_adb();
    return adb && adb_keyboard_report_waiting(adb);
}

// True while a key of an ADB keyboard is held down; the Plus's and the Lisa's
// keyboards are not covered and answer false.
bool system_keyboard_key_held(void) {
    adb_t *adb = input_adb();
    return adb && adb_keyboard_key_held(adb);
}

// True while host mouse input still waits for the guest to take it (ADB:
// motion or a button change not yet reported, or events queued behind one;
// quadrature: motion counts still to play out).  Lisa and machines without
// either path answer false.
bool system_mouse_input_pending(void) {
    adb_t *adb = input_adb();
    if (adb)
        return adb_mouse_input_pending(adb);
    mouse_t *mouse = input_mouse();
    return mouse && mouse_input_pending(mouse);
}

// Injects mouse movement deltas without changing button state.
// Routes to the appropriate hardware path (ADB or quadrature).
// Returns true if deltas were injected, false if no mouse device is available.
bool system_mouse_move(int dx, int dy) {
    adb_t *adb = input_adb();
    if (adb) {
        adb_mouse_move(adb, dx, dy);
        return true;
    }
    mouse_t *mouse = input_mouse();
    if (mouse) {
        mouse_move(mouse, dx, dy);
        return true;
    }
    return false;
}

// Deltas already queued at the ADB device but not yet consumed — see
// adb_mouse_pending().  Returns false (zeros) on non-ADB machines.
bool system_mouse_pending_adb(int *dx, int *dy) {
    if (dx)
        *dx = 0;
    if (dy)
        *dy = 0;
    adb_t *adb = input_adb();
    if (!adb)
        return false;
    adb_mouse_pending(adb, dx, dy);
    return true;
}

// System-level keyboard input wrapper: routes input to appropriate keyboard device model
void system_keyboard_update(key_event_t event, int key) {
    adb_t *adb = input_adb();
    keyboard_t *keyboard = adb ? NULL : input_keyboard();
    if (adb)
        adb_keyboard_event(adb, event, key);
    else if (keyboard)
        keyboard_update(keyboard, event, key);
}

// The machine's keyboard-and-mouse controller that takes the host's input
// itself (the Lisa's COPS): the first object with the role
// "input_controller" whose class carries host_input_ops_t, and its data.
// NULL on a Macintosh, whose keyboard and mouse are reached by their own
// roles (the ADB bus, or the Plus's keyboard and mouse).
static const host_input_ops_t *input_controller(void **self) {
    struct object *o = system_running() ? machine_find_role_node("input_controller", 0) : NULL;
    const class_desc_t *cls = o ? object_class(o) : NULL;
    if (!cls || !cls->role_ops)
        return NULL;
    *self = object_data(o);
    return cls->role_ops;
}

const host_input_ops_t *system_input_controller(void **self) {
    return input_controller(self);
}

// Host-input dispatch: to the machine's input controller where it has one,
// else to the Macintosh keyboard (system_keyboard_update) and the Toolbox
// cursor (debug_mac).  Each returns 0 on success, <0 on failure (unknown
// key/mode, uninitialised memory, no machine).
int system_input_key(int adb_code, bool down) {
    if (!system_config() || adb_code < 0 || adb_code > 0x7F)
        return -EINVAL;
    host_input_log_key(system_config()->host_input, adb_code, down);
    void *self = NULL;
    const host_input_ops_t *ops = input_controller(&self);
    if (ops)
        return ops->key ? ops->key(self, adb_code, down) : -1;
    system_keyboard_update(down ? key_down : key_up, adb_code);
    return 0;
}
int system_input_key_raw(uint8_t byte) {
    void *self = NULL;
    const host_input_ops_t *ops = input_controller(&self);
    return ops && ops->key_raw ? ops->key_raw(self, byte) : -1;
}
int system_input_mouse_move(int x, int y, const char *mode) {
    if (!system_config())
        return -EINVAL;
    void *self = NULL;
    const host_input_ops_t *ops = input_controller(&self);
    // x, y are a delta in the relative modes; an input controller (the
    // Lisa's COPS) takes a position only in "global" (host_input.h)
    mouse_route_t route = ops ? MOUSE_ROUTE_INVALID : input_mouse_mode_parse(mode);
    bool relative = ops ? !(mode && strcmp(mode, "global") == 0) : route == MOUSE_ROUTE_HW;
    host_input_log_mouse(system_config()->host_input, HOST_MOUSE_MOVE, x, y, mode, relative);
    if (ops)
        return ops->mouse_move ? ops->mouse_move(self, x, y, mode) : -1;
    if (route == MOUSE_ROUTE_INVALID)
        return -ENOENT; // unknown mode
    return host_mouse_move_route((long)x, (long)y, route) < 0 ? -1 : 0;
}
int system_input_mouse_button(bool down, const char *mode) {
    if (!system_config())
        return -EINVAL;
    host_input_log_mouse(system_config()->host_input, down ? HOST_MOUSE_DOWN : HOST_MOUSE_UP, 0, 0, mode, false);
    void *self = NULL;
    const host_input_ops_t *ops = input_controller(&self);
    if (ops)
        return ops->mouse_button ? ops->mouse_button(self, down, mode) : -1;
    mouse_route_t route = input_mouse_mode_parse(mode);
    if (route == MOUSE_ROUTE_INVALID)
        return -ENOENT; // unknown mode
    host_mouse_button_route(down, route);
    return 0;
}
