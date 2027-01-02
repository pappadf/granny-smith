// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// host_mouse.c
// The `mouse` object-model class: the host mouse of one machine, a child of
// its `machine.input` node (data: the machine's host_input_t).  Its methods
// inject through the machine's input path (Mac Toolbox cursor, Lisa
// COPS); the Macintosh injection routes (Toolbox globals, hardware deltas,
// A/UX MAE) and the 1 Hz mouse trace are here too.  It holds no mouse_t --
// the Plus quadrature model itself is in mouse.c.

#include "host_input.h"

#include "debug_mac.h"
#include "mac_mem.h"
#include "memory.h"
#include "mmu.h"
#include "object.h"
#include "out.h"
#include "scheduler.h"
#include "system.h"
#include "system_internal.h"
#include "value.h"

#include <stdint.h>
#include <string.h>

// ============================================================================
// Injection routes: where a mouse.move / mouse.click reaches a Macintosh
// ============================================================================
//
// These write the Mac OS Toolbox's low-memory cursor globals or go through
// the hardware model; the Lisa's COPS takes its input through its own
// host_input_ops_t instead.

// Each set_mouse_* route returns -1 when it could not attempt the move at
// all (a missing global, no mouse device) and 0 otherwise; the reason for a
// failure has been printed by then.  The aux route is best-effort past that
// point (see set_mouse_aux).

// Payload of the mouse trace event (bits 0-15 h, bits 16-31 v).
static uint64_t mouse_point_pack(int16_t h, int16_t v) {
    return (uint64_t)(uint16_t)h | ((uint64_t)(uint16_t)v << 16);
}

// Writes absolute cursor position to Mac low-memory globals (MTemp, RawMouse, Mouse, CrsrNew).
// On a PowerPC Mac Mouse is left to the cursor task, which takes it from
// MTemp at the next VBL: that task redraws the pointer only when it finds
// MTemp and Mouse apart, so with Mouse written too the pointer stayed
// at its old place on the screen until the next real movement.
// Note: on SE/30 (and other NuBus-capable Macs), this updates the position globals
// but may not redraw the cursor image on screen until the next slot VBL fires.
static int set_mouse_global(long x, long y) {
    uint32_t addr_MTemp = debug_mac_lookup_global_address("MTemp");
    uint32_t addr_RawMouse = debug_mac_lookup_global_address("RawMouse");
    uint32_t addr_Mouse = debug_mac_lookup_global_address("Mouse");
    uint32_t addr_CrsrNew = debug_mac_lookup_global_address("CrsrNew");
    uint32_t addr_CrsrCouple = debug_mac_lookup_global_address("CrsrCouple");

    if (!addr_MTemp || !addr_RawMouse || !addr_CrsrNew) {
        out_printf("Error: could not resolve mouse-related globals.\n");
        return -EINVAL;
    }

    uint16_t v = (uint16_t)(y & 0xFFFF); // vertical in high word
    uint16_t h = (uint16_t)(x & 0xFFFF); // horizontal in low word

    // Write new position to MTemp and RawMouse (the interrupt-level inputs)
    mac_write16(addr_MTemp, v);
    mac_write16(addr_MTemp + 2, h);
    mac_write16(addr_RawMouse, v);
    mac_write16(addr_RawMouse + 2, h);

    // Also write Mouse directly so GetMouse returns the correct value
    // immediately, unless a coupled PowerPC cursor task is about to set it
    bool task_sets_mouse = system_cpu_is_ppc() && addr_CrsrCouple && mac_read8(addr_CrsrCouple);
    if (addr_Mouse && !task_sets_mouse) {
        mac_write16(addr_Mouse, v);
        mac_write16(addr_Mouse + 2, h);
    }

    // Signal the cursor VBL task: copy CrsrCouple → CrsrNew (standard technique)
    if (addr_CrsrCouple) {
        uint8_t couple = mac_read8(addr_CrsrCouple);
        mac_write8(addr_CrsrNew, couple);
    } else {
        mac_write8(addr_CrsrNew, 0xFF);
    }
    return 0;
}

// Injects relative mouse movement through the hardware path (ADB or quadrature).
// Preserves the current button state on both ADB and non-ADB machines.
static int set_mouse_hw(long dx, long dy) {
    bool injected = system_mouse_move((int)dx, (int)dy);
    if (!injected) {
        out_printf("Error: no mouse device available for hardware injection.\n");
        return -EINVAL;
    }
    return 0;
}

// Translate `va` against the cached user CRP, as that process's own
// user-mode read or write of it.  False if the CRP snapshot is empty, the
// page isn't mapped there, or the process could not make the access itself
// (a Unix program's write-protected text sits at the Toolbox globals'
// addresses).
static bool aux_translate(uint32_t va, bool write, uint32_t *pa) {
    return mmu_translate_with_crp(g_mmu, va, g_mmu->last_user_crp, write, pa);
}

// One Toolbox global the aux route writes: its address, width and value
typedef struct {
    uint32_t va; // user virtual address of the global
    uint32_t pa; // physical address it translates to for a write
    uint16_t value; // value to store
    bool byte; // an 8-bit global (CrsrNew), else a 16-bit word
} aux_store_t;

// Set mouse position under A/UX 3.0 Mac OS compatibility (MAE).
//
// A/UX runs Mac OS apps under the Macintosh Application Environment, a
// per-process user-mode Toolbox emulator.  Each MAE process sees the
// standard Toolbox globals (MTemp $0828, RawMouse $082C, Mouse $0830,
// CrsrNew $08CE, CrsrCouple $08CF) in its own user virtual address
// space.  At the same VAs in supervisor mode A/UX has unrelated kernel
// data — so any write that rides the active SoA is correct only if the
// CPU happens to be in user mode at the instant of the write.
//
// `--global` ignores that distinction: it writes via the active SoA, so
// under A/UX a write made while supervisor is active lands on the kernel's
// $0828 region instead.  Forbidden under A/UX.
//
// `--aux` translates each VA against the *cached user CRP*
// (`mmu_state_t.last_user_crp`, snapshotted by cpu_internal.h on every
// supervisor→user transition) and writes directly to the resolved
// physical address via `memory_phys_write16`.  Three consequences:
//
//   1. The write reaches MAE's MTemp regardless of whether the CPU is
//      currently in supervisor or user mode — the translation uses MAE's
//      page tables, not the active CPU mode.
//   2. The kernel's $0828 region is never touched; A/UX kernel data is
//      safe.
//   3. The Toolbox globals are written exactly once per `set-mouse --aux`
//      call, so there is no recurring race against MAE's own cursor
//      updates.
//
// The cached CRP is that of whichever process ran in user mode last, and
// that is not always a Toolbox one: a Unix program (an X client, a shell)
// has its write-protected text at the same low addresses, and the kernel
// shares those text pages between processes and keeps them cached after
// exit.  A store there would patch the program's code for every later run
// of it.  So each target is translated as the process's own user-mode
// write: unless every one of them is user-writable in that address space
// nothing is written at all, and the move is reported as skipped.
//
// If no user-mode entry has been observed yet (`last_user_crp == 0`),
// the move is likewise reported and skipped.
static int set_mouse_aux(long x, long y) {
    uint32_t addr_MTemp = debug_mac_lookup_global_address("MTemp");
    uint32_t addr_RawMouse = debug_mac_lookup_global_address("RawMouse");
    uint32_t addr_Mouse = debug_mac_lookup_global_address("Mouse");
    uint32_t addr_CrsrNew = debug_mac_lookup_global_address("CrsrNew");
    uint32_t addr_CrsrCouple = debug_mac_lookup_global_address("CrsrCouple");

    if (!addr_MTemp || !addr_RawMouse || !addr_CrsrNew) {
        out_printf("Error: could not resolve mouse-related globals.\n");
        return -EINVAL;
    }
    if (!g_mmu || !g_mmu->enabled) {
        out_printf("set-mouse --aux: MMU not enabled; falling back to active-SoA write.\n");
        return set_mouse_global(x, y);
    }
    if (g_mmu->last_user_crp == 0) {
        // Reported, not failed: the guest has not entered user mode yet,
        // which is a state of the guest rather than a fault in the request.
        out_printf("set-mouse --aux: no user-mode CRP observed yet; run the guest into user mode first.\n");
        return 0;
    }

    uint16_t v = (uint16_t)(y & 0xFFFF); // vertical word
    uint16_t h = (uint16_t)(x & 0xFFFF); // horizontal word

    // Read CrsrCouple, which CrsrNew is set from to signal MAE's cursor VBL
    // task (the standard technique, used by --global too).
    uint8_t couple = 0xFF;
    uint32_t couple_pa = 0;
    if (addr_CrsrCouple && aux_translate(addr_CrsrCouple, false, &couple_pa))
        couple = memory_phys_read8(couple_pa);

    // The Toolbox position globals, and the cursor-moved flag
    aux_store_t stores[7];
    int n = 0;
    stores[n++] = (aux_store_t){addr_MTemp, 0, v, false};
    stores[n++] = (aux_store_t){addr_MTemp + 2, 0, h, false};
    stores[n++] = (aux_store_t){addr_RawMouse, 0, v, false};
    stores[n++] = (aux_store_t){addr_RawMouse + 2, 0, h, false};
    if (addr_Mouse) {
        stores[n++] = (aux_store_t){addr_Mouse, 0, v, false};
        stores[n++] = (aux_store_t){addr_Mouse + 2, 0, h, false};
    }
    stores[n++] = (aux_store_t){addr_CrsrNew, 0, couple, true};

    // Every one must be user-writable in the cached address space, or it is
    // not a Toolbox one and nothing is written.
    int writable = 0;
    for (int i = 0; i < n; i++)
        if (aux_translate(stores[i].va, true, &stores[i].pa))
            writable++;
    uint32_t crp = (uint32_t)(g_mmu->last_user_crp & 0xFFFFFFFF);
    if (writable != n) {
        // Best-effort: a process without MAE's globals (a Unix program, e.g.
        // under X11) is a state of the guest, reported rather than failed.
        out_printf("set-mouse --aux: skipped, the address space of user CRP $%08X is not a Toolbox one "
                   "(%d/%d mouse globals user-writable); nothing written\n",
                   crp, writable, n);
        return 0;
    }

    // Write them into MAE's address space
    int ok = 0;
    for (int i = 0; i < n; i++) {
        bool done = stores[i].byte ? memory_phys_write8(stores[i].pa, (uint8_t)stores[i].value)
                                   : memory_phys_write16(stores[i].pa, stores[i].value);
        if (done)
            ok++;
    }

    out_printf("set-mouse --aux: wrote MTemp/RawMouse/Mouse = (h=%d, v=%d) via MAE CRP $%08X (%d/%d writes ok)\n",
               (int)x, (int)y, crp, ok, n);
    return 0;
}

// Default set-mouse: absolute coordinates, platform-dependent strategy.
// ADB (SE/30): computes deltas from current position and injects via ADB hardware.
// Non-ADB (Plus): writes globals directly.
static int set_mouse_default(long x, long y) {
    uint32_t addr_MTemp = debug_mac_lookup_global_address("MTemp");
    if (!addr_MTemp) {
        out_printf("Error: could not resolve MTemp.\n");
        return -EINVAL;
    }

    // Read current cursor position from MTemp
    int16_t cur_v = (int16_t)mac_read16(addr_MTemp);
    int16_t cur_h = (int16_t)mac_read16(addr_MTemp + 2);
    int dx = (int)x - (int)cur_h;
    int dy = (int)y - (int)cur_v;

    // Closed-loop correction: MTemp lags the injected deltas (ADB poll
    // plus — on machines whose cursor rides the Cursor Device Manager,
    // like the PCI PowerMacs — a VBL task before MTemp moves).  Host
    // events arrive faster than that loop turns around, so subtract
    // whatever is still queued at the ADB device or the correction gets
    // injected once per host event instead of once — overshoot and
    // rubber-banding.
    int pend_dx = 0, pend_dy = 0;
    bool has_adb = system_mouse_pending_adb(&pend_dx, &pend_dy);
    dx -= pend_dx;
    dy -= pend_dy;

    // On ADB machines, inject deltas through ADB so the ROM ISR naturally
    // updates the cursor position (including the screen cursor image).
    // Non-ADB machines (Plus) fall through to global writes.
    if (has_adb) {
        if (dx != 0 || dy != 0)
            system_mouse_move(dx, dy); // routes through ADB on an ADB machine
        return 0;
    }
    return set_mouse_global(x, y);
}

// Set the mouse cursor position via the requested route (mouse_route_t).
// Returns 0 on success, a negative errno if memory is unavailable or the route failed.
// Coordinates are clamped to int16 for the absolute routes (global / aux /
// default) since the Mac OS Point type is 16-bit signed; the hardware route
// passes deltas through unchanged.
int host_mouse_move_route(long x, long y, mouse_route_t route) {
    if (!system_memory())
        return -EINVAL;
    if (route != MOUSE_ROUTE_HW) {
        if (x < INT16_MIN)
            x = INT16_MIN;
        else if (x > INT16_MAX)
            x = INT16_MAX;
        if (y < INT16_MIN)
            y = INT16_MIN;
        else if (y > INT16_MAX)
            y = INT16_MAX;
    }
    switch (route) {
    case MOUSE_ROUTE_GLOBAL:
        return set_mouse_global(x, y);
    case MOUSE_ROUTE_HW:
        return set_mouse_hw(x, y);
    case MOUSE_ROUTE_AUX:
        return set_mouse_aux(x, y);
    case MOUSE_ROUTE_DEFAULT:
        return set_mouse_default(x, y);
    case MOUSE_ROUTE_INVALID:
        break;
    }
    return -EINVAL;
}

// ---- trace-mouse implementation ----
// A 1 Hz event that reads the classic Mac low-memory Mouse (Point {v,h}) and
// prints it when it changes.  The event is the trace's only state: the
// payload is the last sample printed (bit 32 = there is one), and the trace
// is on exactly while the event is pending.

#define TRACE_MOUSE_INTERVAL_NS 1000000000ULL // 1 s
#define TRACE_MOUSE_HAVE_LAST   (1ull << 32)

void host_mouse_trace_tick(void *source, uint64_t data) {
    uint32_t addr_Mouse = debug_mac_lookup_global_address("Mouse");
    if (!addr_Mouse) {
        // Not rescheduling ends the trace (its event IS its state).
        out_printf("[trace-mouse] the Mouse global is unknown; trace stopped\n");
        return;
    }
    // Mac-world address, like every other global read here (debug_mac_xlate)
    int16_t v = (int16_t)mac_read16(addr_Mouse);
    int16_t h = (int16_t)mac_read16(addr_Mouse + 2);
    uint64_t sample = mouse_point_pack(h, v) | TRACE_MOUSE_HAVE_LAST;
    if (sample != data)
        out_printf("[trace-mouse] h=%d v=%d\n", h, v);
    scheduler_new_cpu_event(system_scheduler(), host_input_trace_event(source), sample, 0, TRACE_MOUSE_INTERVAL_NS);
}

// === Mouse trace control ==============================================

void host_mouse_set_trace(struct host_input *hi, bool enabled) {
    scheduler_t *sched = system_scheduler();
    sched_event_t trace = host_input_trace_event(hi);
    if (enabled == has_event(sched, trace))
        return;
    if (enabled)
        scheduler_new_cpu_event(sched, trace, 0, 0, TRACE_MOUSE_INTERVAL_NS);
    else
        remove_event(sched, trace);
}

// ---- mouse-button implementation ----
// Injects a mouse button state change.
// --hw (default): routes through hardware emulation (ADB or VIA PB3), which causes
//   the ROM's device handler to write MBState and post mouseDown/mouseUp events.
// --global: writes MBState directly.  On Mac Plus, sets MBTicks to a future value
//   to prevent the VIA interrupt from overwriting MBState (the debounce hack).
//   No event is posted, so event-driven code won't see the click — use --hw for that.

// Writes button state directly to MBState, with MBTicks hack for Mac Plus safety.
static void mouse_button_global(bool button_down) {
    uint32_t addr_MBState = debug_mac_lookup_global_address("MBState");
    uint32_t addr_MBTicks = debug_mac_lookup_global_address("MBTicks");
    uint32_t addr_Ticks = debug_mac_lookup_global_address("Ticks");

    if (!addr_MBState) {
        out_printf("Error: could not resolve MBState.\n");
        return;
    }

    // MBState bit 7: 0 = button down, 0x80 = button up
    mac_write8(addr_MBState, button_down ? 0x00 : 0x80);

    // MBTicks hack: set MBTicks to a far-future value to prevent the VIA
    // interrupt from overwriting MBState.  Required on Mac Plus where the
    // VIA ISR continuously polls the physical button.  Safe on ADB machines
    // too (the field is unused there).
    if (addr_MBTicks && addr_Ticks) {
        uint32_t ticks = mac_read32(addr_Ticks);
        mac_write32(addr_MBTicks, ticks + 100);
    }
}

// Inject a mouse button up/down event via the requested route.
//   GLOBAL = Mac OS Toolbox MBState write
//   HW / DEFAULT / AUX = ADB/VIA PB3 hardware emulation.  AUX has no
//   button-specific path: the button is hardware state, not a per-process
//   Toolbox global, so the hardware route already reaches MAE.
void host_mouse_button_route(bool button_down, mouse_route_t route) {
    switch (route) {
    case MOUSE_ROUTE_GLOBAL:
        mouse_button_global(button_down);
        break;
    case MOUSE_ROUTE_HW:
    case MOUSE_ROUTE_DEFAULT:
    case MOUSE_ROUTE_AUX:
    case MOUSE_ROUTE_INVALID:
        system_mouse_update(button_down, 0, 0);
        break;
    }
}

// === Object-model class descriptor =========================================
//
// `mouse`. Methods move(x, y), click(down), trace(enabled).  Each acts on the
// machine whose input node it is.

// Mode-string → mouse_route_t for host_mouse_*_route().
// The single mode parser, declared in host_input.h and also used by the machine
// side (system.c).  See the header for the mapping.
mouse_route_t input_mouse_mode_parse(const char *mode) {
    if (!mode || !*mode || strcmp(mode, "default") == 0)
        return MOUSE_ROUTE_DEFAULT;
    if (strcmp(mode, "global") == 0)
        return MOUSE_ROUTE_GLOBAL;
    if (strcmp(mode, "hw") == 0 || strcmp(mode, "relative") == 0)
        return MOUSE_ROUTE_HW;
    if (strcmp(mode, "aux") == 0)
        return MOUSE_ROUTE_AUX;
    return MOUSE_ROUTE_INVALID;
}

// The route a mode argument names (default when absent / not a string)
static mouse_route_t mouse_mode_route(const value_t *v) {
    if (!v || v->kind != VK_STRING || !v->s)
        return MOUSE_ROUTE_DEFAULT;
    return input_mouse_mode_parse(v->s);
}

#define MOUSE_MOVE_ARG_MAX 1000000

static DEF_METHOD(mouse_method_move) {
    if (!system_config())
        return val_err("mouse.move: no machine");
    int64_t x = argv[0].i;
    int64_t y = argv[1].i;
    // The machine takes int: reject rather than truncate (0x100000004 would
    // otherwise move 4 pixels).  1e6 is far beyond any screen or useful delta.
    if (x < -MOUSE_MOVE_ARG_MAX || x > MOUSE_MOVE_ARG_MAX || y < -MOUSE_MOVE_ARG_MAX || y > MOUSE_MOVE_ARG_MAX)
        return val_err("mouse.move: x/y out of range");
    const char *modestr = (argc >= 3 && argv[2].kind == VK_STRING && argv[2].s) ? argv[2].s : "default";
    // Validate the cursor mode up front so a bad mode gives a clear error.
    if ((argc >= 3) && mouse_mode_route(&argv[2]) == MOUSE_ROUTE_INVALID)
        return val_err("mouse.move: mode must be one of \"default\"/\"relative\"/\"global\"/\"hw\"/\"aux\"");
    // Inject through the machine: Mac Toolbox cursor / Lisa COPS —
    // one uniform path.
    int err = system_input_mouse_move((int)x, (int)y, modestr);
    if (err == -ENOTSUP)
        return val_err("mouse.move: this machine's mouse takes relative moves only (leave out \"global\")");
    if (err < 0)
        return val_err("mouse.move: machine rejected request");
    return val_none();
}

static DEF_METHOD(mouse_method_click) {
    if (!system_config())
        return val_err("mouse.click: no machine");
    bool down = (argc >= 1 && argv[0].kind == VK_BOOL) ? argv[0].b : true;
    const char *modestr = (argc >= 2 && argv[1].kind == VK_STRING && argv[1].s) ? argv[1].s : "default";
    // Validate the cursor mode up front so a bad mode gives a clear error.
    if ((argc >= 2) && mouse_mode_route(&argv[1]) == MOUSE_ROUTE_INVALID)
        return val_err("mouse.click: mode must be one of \"default\"/\"relative\"/\"global\"/\"hw\"/\"aux\"");
    // Inject through the machine (Mac Toolbox cursor / Lisa COPS).
    if (system_input_mouse_button(down, modestr) < 0)
        return val_err("mouse.click: machine rejected request");
    return val_none();
}

// `pending`: host input the guest has not taken yet -- poll it to wait for a
// click or a move to land instead of guessing a tick count.
static DEF_GETTER(mouse_attr_pending) {
    if (!system_config())
        return val_err("mouse.pending: no machine");
    return val_bool(system_mouse_input_pending());
}

static DEF_METHOD(mouse_method_trace) {
    host_mouse_set_trace((host_input_t *)object_data(self), argv[0].b);
    return val_none();
}

// Omitting `mode` is the mode named "default".
static const value_t mouse_def_mode = {.kind = VK_STRING, .s = (char *)"default"};

static const arg_decl_t mouse_move_args[] = {
    {.name = "x", .kind = VK_INT, .doc = "Target X coordinate"},
    {.name = "y", .kind = VK_INT, .doc = "Target Y coordinate"},
    {.name = "mode",
     .kind = VK_STRING,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .default_value = &mouse_def_mode,
     .doc = "\"default\" (a Mac: absolute Toolbox cursor; a Lisa: deltas), \"relative\" (deltas, every machine), "
            "\"global\" (Toolbox MTemp), \"hw\" (= relative), or \"aux\" (A/UX MAE)"},
};
// `mouse.click()` with no arguments is a press, so the slot has a real
// default rather than none.
static const value_t mouse_click_def_down = {.kind = VK_BOOL, .width = 1, .b = true};

static const arg_decl_t mouse_click_args[] = {
    {.name = "down",
     .kind = VK_BOOL,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .default_value = &mouse_click_def_down,
     .doc = "true = press, false = release"                                                                },
    {.name = "mode",
     .kind = VK_STRING,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .default_value = &mouse_def_mode,
     .doc = "\"default\" (per-platform), \"global\" (Toolbox MBState), \"hw\" (raw), or \"aux\" (A/UX MAE)"},
};
static const arg_decl_t mouse_trace_args[] = {
    {.name = "enabled", .kind = VK_BOOL, .doc = "true = log mouse position once per second"},
};

static const member_t mouse_members[] = {
    {.kind = MK_ATTR,
     .name = "pending",
     .doc = "True while host mouse input waits for the guest: unreported motion, button changes, queued clicks",
     .attr = {.type = VK_BOOL, .get = mouse_attr_pending}                                         },
    {.kind = MK_METHOD,
     .name = "move",
     .doc = "Set mouse position; optional mode chooses the routing path",
     .method = {.args = mouse_move_args, .nargs = 3, .result = VK_NONE, .fn = mouse_method_move}  },
    {.kind = MK_METHOD,
     .name = "click",
     .doc = "Press or release the mouse button; optional mode chooses the routing path",
     .method = {.args = mouse_click_args, .nargs = 2, .result = VK_NONE, .fn = mouse_method_click}},
    {.kind = MK_METHOD,
     .name = "trace",
     .doc = "Toggle the 1 Hz mouse-position trace logger",
     .method = {.args = mouse_trace_args, .nargs = 1, .result = VK_NONE, .fn = mouse_method_trace}},
};

static const class_desc_t mouse_class = {
    .name = "host_mouse",
    .doc = "The host mouse as the guest sees it: move, click, trace",
    .members = mouse_members,
    .n_members = sizeof(mouse_members) / sizeof(mouse_members[0]),
};

// === Per-machine node ========================================================
//
// `machine.input.mouse`: its data is the machine's host input (host_input.c),
// which builds it with the machine and destroys it with the `input` node.

struct object *host_mouse_attach(struct object *input, host_input_t *hi) {
    return object_attach_new(input, &mouse_class, hi, "mouse", "Mouse", 20);
}
