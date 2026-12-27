// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// system.c
// Generic emulator lifecycle: creation, destruction, checkpointing, and
// shared device coordination. Machine-specific init/teardown logic lives in
// the machine's own source file (e.g., src/machines/compact/compact.c) and is invoked
// through the hw_profile_t callback interface.

#include "system_internal.h" // full config_t definition (includes system.h transitively)

#include "adb.h"
#include "appletalk.h"
#include "build_id.h"
#include "card_slots.h"
#include "checkpoint.h"
#include "checkpoint_images.h"
#include "checkpoint_machine.h"
#include "codec.h"
#include "consistency.h"
#include "cpu.h"
#include "debug_mac.h" // the Toolbox cursor, a Macintosh's host mouse
#include "description.h"
#include "display.h"
#include "display_class.h" // display_role_ops_t
#include "drive_catalog.h"
#include "floppy.h"
#include "gs_assert.h"
#include "host_input.h"
#include "image.h"
#include "image_class.h"
#include "image_kind.h"
#include "image_wrap.h"
#include "keyboard.h"
#include "log.h"
#include "machine_profile.h"
#include "media_ejected.h"
#include "memory.h"
#include "mouse.h"
#include "out.h"
#include "platform_hooks.h"
#include "ppc.h" // ppc_debug_if (the PPC main-CPU debug seam)
#include "rom.h"
#include "root.h"
#include "rtc.h"
#include "scc.h"
#include "scheduler.h"
#include "scsi.h"
#include "scsi_internal.h"
#include "shell.h"
#include "sound.h"
#include "status.h"
#include "storage_util.h"
#include "vfs.h"
#include "via.h"
#include "vrom.h"
#include "event/event.h"
#include "record/record.h"

#include <dirent.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

LOG_USE_CLASS(machine);
LOG_DECLARE_GATE(checkpoint);

static void machine_nodes_destroy(config_t *cfg);

// The active machine (NULL before the first boot), private to this file:
// everyone else reads it through system_config().
// Ownership contract: system.c is the only writer -- system_install publishes
// a fully built config and system_destroy clears the pointer when it destroys
// the config it names -- and every reader is expected to run on the emulator
// thread, so no barrier is needed today (nothing enforces this; a reader on
// another thread needs a real publication protocol first).  A constructor
// never reads it (it uses the cfg it was given; nothing checks this).
static config_t *global_emulator = NULL;

// True while system_create builds the machine global_emulator names (its
// objects' construct and connect, a restore's loads): the accessors below
// assert it is false, since a constructor uses the cfg it was given
// (ARCHITECTURE.md, "Dependency Injection").  system_running() is the one
// reader allowed during a build: an observer (a log line's PC decoration)
// and the build engine itself (machine_build_config).
static bool s_building;

// An accessor reached during a build.  The flag drops first: the assertion's
// own diagnostics (the backtrace, the scheduler it pauses) read the machine
// through these accessors and would otherwise fail again inside the report.
#ifdef GS_FAST
#define ASSERT_NOT_BUILDING(name) ((void)0)
#else
#define ASSERT_NOT_BUILDING(name)                                                                                      \
    do {                                                                                                               \
        if (s_building) {                                                                                              \
            s_building = false;                                                                                        \
            GS_ASSERTF(false, "%s() during a machine build: a constructor uses its cfg", name);                        \
        }                                                                                                              \
    } while (0)
#endif

// The running machine's input devices, found by role: its ADB bus, else the
// quadrature mouse and the M0110 keyboard of a compact PAL board.  None on a
// Lisa (its COPS takes host input itself: system_input_controller).
static adb_t *input_adb(void) {
    return global_emulator ? machine_find_role("adb", 0) : NULL;
}
static mouse_t *input_mouse(void) {
    return global_emulator ? machine_find_role("mouse", 0) : NULL;
}
static keyboard_t *input_keyboard(void) {
    return global_emulator ? machine_find_role("keyboard", 0) : NULL;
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

// Hardware RESET line: calls the machine's reset handler to reinitialize
// peripherals.  On SE/30: VIA1 re-enables ROM overlay, MMU disabled.
// LEVEL 2 -- a machine reset: the reset button, Finder > Restart, the Cuda's
// CMD_RESET, a double bus fault.  Bus reset plus the CPU back to its vector,
// which is the entire difference from level 1.
//
// The two callers of the old
// system_hardware_reset() had incompatible expectations: cpu_hardware_reset()
// called it and then reset the CPU itself, while cuda_reset_event() called it
// ALONE.  That was survivable on PDM and TNT only because their board reset
// handlers happened to call ppc_reset() from inside the bus half.  On the AV
// families nothing reset the 68040 at all, so a guest Cuda CMD_RESET -- which
// is how System 7.5 restarts an AV machine -- re-armed the ROM overlay and
// left the CPU executing from wherever it was: RAM yanked out from under
// $00000000 with the machine still running.
//
// One entry point now does both halves, in the order the hardware imposes:
// the overlay must be back before the vectors at $0/$4 are read.
// The CPU to its reset vector: the 68k cores fetch SSP and PC from the ROM,
// the PowerPC goes to its reset state.  The CPU half of a warm reset (level
// 2); a power-on's is the CPU's own, taken when it next runs.
static void system_cpu_reset(config_t *cfg) {
    if (cfg->cpu) {
        if (cfg->machine && cfg->machine->cpu_model == CPU_MODEL_68040)
            cpu_reset_to_vector_68040(cfg->cpu);
        else
            cpu_reset_to_vector_68030(cfg->cpu);
    } else if (cfg->ppc) {
        ppc_reset(cfg->ppc);
    }
}

// Weak (here, not on the declaration) so a unit suite's stub_system.c
// definition overrides it.
__attribute__((weak)) void system_machine_reset(void) {
    config_t *cfg = global_emulator;
    if (!cfg)
        return;

    system_reset_devices(); // level 1: the board's /RESET net
    system_cpu_reset(cfg);
}

// LEVEL 3 -- a power cycle (machine.restart).  Switching a machine off and on
// does not replace its chips: the CPU goes to its vector, the chipset to
// power-on and DRAM loses its contents, while the battery-backed store, the
// disks in the drives and the latched switches stay exactly where they were.
// So this is power_on over the tree, as a new machine's is (the RAM cleared --
// deterministic, where real DRAM would come up indeterminate; the clear is
// what makes the ROM's warm-start check take the cold path), then the board's
// /RESET net.  The CPU's power_on leaves its reset pending: it is taken when
// the CPU next runs, so the vector fetch reads a cold machine with the
// overlay armed.
void system_machine_power_cycle(void) {
    config_t *cfg = global_emulator;
    if (!cfg || !cfg->memory_map)
        return;
    // The supply is on again after a soft power-off
    bool was_off = cfg->powered_off;
    cfg->powered_off = false;
    // power_on over the machine's tree: each object's own (DRAM loses its
    // contents, the ADB devices lose power, a board's power-on-only latches
    // come back, ...)
    object_power_on_tree(machine_object(), machine_object_life, cfg);
    // Expansion cards lose their VRAM as main RAM does
    card_slots_power_cycle(cfg);
    system_reset_devices();
    consistency_check(cfg, "power_on");
    // The page leaves "Powered off" (the Lisa's COPS says so itself)
    if (was_off)
        event_emitf(GS_EVENT_STATE, "{\"event\":\"power\",\"state\":\"on\"}");
}

// The machine switches its own supply off (system.h).  A 68K CPU is held as
// a switched-off one (cpu_power_off: stopped, interrupts masked) until the
// power cycle's reset; a PowerPC simply is not run again.
void system_power_off(void) {
    config_t *cfg = global_emulator;
    if (!cfg || cfg->powered_off)
        return;
    cfg->powered_off = true;
    if (cfg->cpu)
        cpu_power_off(cfg->cpu);
    if (cfg->scheduler)
        scheduler_stop(cfg->scheduler);
    event_emitf(GS_EVENT_STATE, "{\"event\":\"power\",\"state\":\"off\"}");
    out_printf("machine powered off (machine.restart switches it on again)\n");
    LOG(2, "%s soft power-off: the machine is off", cfg->machine ? cfg->machine->name : "machine");
}

void system_power_off_pulse(void *context, uint32_t word) {
    (void)context;
    (void)word;
    system_power_off();
}

bool system_powered_off(void) {
    return global_emulator && global_emulator->powered_off;
}

// Level 1 -- the board's /RESET net: the 68k RESET instruction asserts it,
// and every warmer level starts with it.  It resets the external chips (the
// SCSI buses, the VIAs -- VIA1's Overlay output going high is why the ROM
// overlay comes back --, the RTC, the SCC, the floppy chip, the expansion
// cards ...) and not the CPU core (registers / caches / MMU), which is why
// the boot ROM reconfigures the MMU itself (PMOVE) right after executing
// RESET.  A Mac warm restart (Finder > Restart) runs exactly this: mask
// interrupts, RESET, set up the MMU, jump to the boot entry.
//
// The net is the machine's tree: each object on it is reset by its own
// lifecycle's reset (object_life_t.reset) -- a board's the decode state it
// holds (the ROM overlay) and the chips whose reset it fans out, a card's its
// bus's RST#.  Weak so the single-step CPU suite, which executes the RESET
// opcode without system.c, links its stub instead.
static uint32_t s_reset_count; // assertions of the /RESET net (system_reset_count)

__attribute__((weak)) void system_reset_devices(void) {
    config_t *cfg = global_emulator;
    if (!cfg)
        return;
    s_reset_count++; // the machine goes back through its boot code
    object_reset_tree(machine_object(), machine_object_life, cfg);
}

uint32_t system_reset_count(void) {
    return s_reset_count;
}

// One accessor for the active machine's subsystem `field`: NULL with no
// machine (the machine being built is the running one).  Adding a subsystem accessor is
// this one line plus its declaration in system.h.
#define DEFINE_SUBSYSTEM_ACCESSOR(type, name, field)                                                                   \
    type *name(void) {                                                                                                 \
        ASSERT_NOT_BUILDING(#name);                                                                                    \
        return global_emulator ? global_emulator->field : NULL;                                                        \
    }

DEFINE_SUBSYSTEM_ACCESSOR(scheduler_t, system_scheduler, scheduler) // the scheduler
DEFINE_SUBSYSTEM_ACCESSOR(memory_map_t, system_memory, memory_map) // the memory map
DEFINE_SUBSYSTEM_ACCESSOR(debug_t, system_debug, debugger) // the debugger
DEFINE_SUBSYSTEM_ACCESSOR(cpu_t, system_cpu, cpu) // the 68K main CPU (NULL on PowerPC)

// Main-CPU debug interface accessor.  Returns NULL until
// a machine with a main CPU has been built (ctx doubles as the "populated"
// flag — system_create fills the vtable right after the build).
const struct cpu_debug_if *system_cpu_debug_if(void) {
    if (!global_emulator || !global_emulator->cpu_dbg.ctx)
        return NULL;
    return &global_emulator->cpu_dbg;
}

// The active machine configuration (what host-input/object methods act on).
config_t *system_config(void) {
    ASSERT_NOT_BUILDING("system_config");
    return global_emulator;
}

// The machine that exists, the one being built included (see the header).
config_t *system_running(void) {
    return global_emulator;
}

// One held image's counters into its kind's sums.
typedef struct {
    uint64_t *reads, *writes;
} io_counts_t;

static void io_count_one(struct object *node, image_t *img, void *ud) {
    (void)node;
    io_counts_t *c = ud;
    image_kind_t kind = image_get_kind(img);
    int k = kind == IMAGE_KIND_FLOPPY ? DRIVE_KIND_FD : kind == IMAGE_KIND_CD ? DRIVE_KIND_CD : DRIVE_KIND_HD;
    c->reads[k] += image_get_reads(img);
    c->writes[k] += image_get_writes(img);
}

// Per-kind sums of the I/O counters of the images the machine's bays hold;
// host-side browsing opens its own handles and never counts.  An ejected
// image does no I/O, so it never lights.
void system_drive_io_counts(uint64_t reads[DRIVE_KIND_COUNT], uint64_t writes[DRIVE_KIND_COUNT]) {
    for (int k = 0; k < DRIVE_KIND_COUNT; k++)
        reads[k] = writes[k] = 0;
    if (global_emulator) {
        io_counts_t c = {reads, writes};
        image_objects_each_held(io_count_one, &c);
    }
}

// The machine's keyboard-and-mouse controller that takes the host's input
// itself (the Lisa's COPS): the first object with the role
// "input_controller" whose class carries host_input_ops_t, and its data.
// NULL on a Macintosh, whose keyboard and mouse are reached by their own
// roles (the ADB bus, or the Plus's keyboard and mouse).
static const host_input_ops_t *input_controller(void **self) {
    struct object *o = global_emulator ? machine_find_role_node("input_controller", 0) : NULL;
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
    if (!global_emulator || adb_code < 0 || adb_code > 0x7F)
        return -1;
    host_input_log_key(global_emulator->host_input, adb_code, down);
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
    if (!global_emulator)
        return -1;
    void *self = NULL;
    const host_input_ops_t *ops = input_controller(&self);
    // x, y are a delta in the relative modes; an input controller (the
    // Lisa's COPS) takes a position only in "global" (host_input.h)
    mouse_route_t route = ops ? MOUSE_ROUTE_INVALID : input_mouse_mode_parse(mode);
    bool relative = ops ? !(mode && strcmp(mode, "global") == 0) : route == MOUSE_ROUTE_HW;
    host_input_log_mouse(global_emulator->host_input, HOST_MOUSE_MOVE, x, y, mode, relative);
    if (ops)
        return ops->mouse_move ? ops->mouse_move(self, x, y, mode) : -1;
    if (route == MOUSE_ROUTE_INVALID)
        return -1; // unknown mode
    return debug_mac_set_mouse_mode((long)x, (long)y, route) < 0 ? -1 : 0;
}
int system_input_mouse_button(bool down, const char *mode) {
    if (!global_emulator)
        return -1;
    host_input_log_mouse(global_emulator->host_input, down ? HOST_MOUSE_DOWN : HOST_MOUSE_UP, 0, 0, mode, false);
    void *self = NULL;
    const host_input_ops_t *ops = input_controller(&self);
    if (ops)
        return ops->mouse_button ? ops->mouse_button(self, down, mode) : -1;
    mouse_route_t route = input_mouse_mode_parse(mode);
    if (route == MOUSE_ROUTE_INVALID)
        return -1; // unknown mode
    debug_mac_mouse_button_mode(down, route);
    return 0;
}

display_t *system_display_synced(void) {
    return system_display_synced_of(global_emulator);
}

display_t *system_display_synced_of(config_t *cfg) {
    display_t *d = system_display_of(cfg);
    display_sync_pixels(d);
    return d;
}

// The machine's built-in display: the first object with the role "display"
// whose class says how to reach its raster (display_role_ops_t) and that has
// one now.  NULL with none.
static display_t *builtin_display(void) {
    struct object *o;
    for (int n = 0; (o = machine_find_role_node("display", n)) != NULL; n++) {
        const class_desc_t *cls = object_class(o);
        const display_role_ops_t *ops = cls ? cls->role_ops : NULL;
        display_t *d = ops && ops->display ? ops->display(object_data(o)) : NULL;
        if (d)
            return d;
    }
    return NULL;
}

// System-level display accessor: the display device the monitor is plugged
// into.  A card (or a built-in video that is a slot device -- the SE/30's,
// the IIci's RBV, the TNT's Control, Gossamer's Rage Pro) marked connected
// by the configuration wins; otherwise the machine's own built-in video, its
// display controller (the Plus's, the Lisa's, the DAFB, CIVIC, Ariel, the
// V8's, Platinum).  Returns NULL when no machine is booted or the booted
// machine has no screen (a IIcx with no card seated, or a configuration that
// plugs no monitor in).
display_t *system_display(void) {
    return system_display_of(global_emulator);
}

// The last boot's note on an emptied seat (system_display_note)
static char s_display_note[192];

void system_set_display_note(const char *note) {
    snprintf(s_display_note, sizeof s_display_note, "%s", note ? note : "");
}

const char *system_display_note(void) {
    return s_display_note;
}

display_t *system_display_of(config_t *cfg) {
    if (!cfg || !cfg->machine)
        return NULL;
    display_t *connected = card_slots_display(cfg);
    if (connected)
        return connected;
    return builtin_display();
}

// Check if emulator is initialized and running
bool system_is_initialized(void) {
    return global_emulator != NULL;
}

// Whether the current machine's main CPU is a PowerPC (false with none)
bool system_cpu_is_ppc(void) {
    return global_emulator && cpu_arch_for_model(global_emulator->machine->cpu_model) == CPU_ARCH_PPC;
}

// Return the id of the current machine, or NULL if none is active
const char *system_machine_model_id(void) {
    if (!global_emulator || !global_emulator->machine)
        return NULL;
    return global_emulator->machine->id;
}

// Floppy insertion through the machine's floppy controller: the first object
// with the role "floppy_controller" whose class carries floppy_role_ops_t (a
// Mac's IWM, SWIM, SWIM3 or New Age; the Lisa's parallel FDC), bounded by the
// configuration's drive count (machine_floppy_count): a drive the machine
// does not have refuses a disk and holds none.  With no controller nothing
// can be inserted, and every drive answers "occupied" so none is picked.
static const floppy_role_ops_t *fd_controller(void **self) {
    struct object *o;
    for (int n = 0; (o = machine_find_role_node("floppy_controller", n)) != NULL; n++) {
        const class_desc_t *cls = object_class(o);
        if (cls && cls->role_ops) {
            *self = object_data(o);
            return cls->role_ops;
        }
    }
    return NULL;
}

static bool sys_fd_is_inserted(config_t *cfg, int drive) {
    if (drive < 0 || drive >= machine_floppy_count(cfg))
        return false;
    void *self = NULL;
    const floppy_role_ops_t *ops = fd_controller(&self);
    return ops ? ops->present(self, drive) : true;
}

static int sys_fd_insert(config_t *cfg, int drive, image_t *disk) {
    if (drive < 0 || drive >= machine_floppy_count(cfg))
        return -1;
    void *self = NULL;
    const floppy_role_ops_t *ops = fd_controller(&self);
    return ops ? ops->insert(self, drive, disk) : -1;
}

// ============================================================================
// Static helpers for inlined command logic (shared by unified handlers)
// ============================================================================

// The running machine's floppy module (see the header).
floppy_t *system_floppy(void) {
    struct object *o;
    for (int n = 0; (o = machine_find_role_node("floppy_controller", n)) != NULL; n++) {
        floppy_t *f = floppy_from_object(o);
        if (f)
            return f;
    }
    return NULL;
}

static int sys_fd_count(config_t *cfg) {
    floppy_t *floppy = system_floppy();
    int n = floppy ? floppy_drive_count(floppy) : profile_floppy_count(cfg->machine);
    return n > FLOPPY_NUM_DRIVES ? FLOPPY_NUM_DRIVES : n;
}

// The drive to put a disk in: `preferred` when it exists and is free, else
// with preferred == -1 the first free one.  -1 with the reason printed when
// there is none.  An explicit drive is a request, not a hint: fail rather than
// silently load the disk into another drive (a caller feeding a guest that
// is waiting on drive 1 must never have its disk land in drive 0).
static int sys_fd_pick(config_t *cfg, int preferred, const char *who) {
    int n = sys_fd_count(cfg);
    if (preferred < -1 || preferred >= n) {
        out_printf("%s: no machine.floppy.drive[%d] (this machine has %d).\n", who, preferred, n);
        return -1;
    }
    if (preferred != -1) {
        if (sys_fd_is_inserted(cfg, preferred)) {
            out_printf("%s: machine.floppy.drive[%d] is already occupied.\n", who, preferred);
            return -1;
        }
        return preferred;
    }
    for (int d = 0; d < n; d++)
        if (!sys_fd_is_inserted(cfg, d))
            return d;
    if (n == 0)
        out_printf("%s: this machine has no floppy drive.\n", who);
    else
        out_printf("%s: no free floppy drive.\n", who);
    return -1;
}

// Why floppy drive `drive` of `cfg` cannot read `disk`, or NULL when it can.
// A drive reads its own kind's disks and the smaller ones of its family
// (machine_profile.h: a 400K drive 400K disks, an 800K drive 400K and 800K
// GCR ones, a SuperDrive all four): a 1.4 MB disk in a Plus's 800K drive was
// taken, and the Mac ejected it (E1-11).  Drive N is the profile's position
// N: positions fill in order (machine_config.c, "needs a drive first").
static const char *fd_fit_refusal(config_t *cfg, int drive, image_layout_t layout) {
    const floppy_slot_t *slots = cfg && cfg->machine ? cfg->machine->floppy_slots : NULL;
    for (int i = 0; slots && slots[i].label; i++) {
        if (i != drive)
            continue;
        switch (slots[i].kind) {
        case FLOPPY_400K:
            return layout == IMAGE_LAYOUT_GCR400 ? NULL : "this drive reads 400K disks only";
        case FLOPPY_800K:
            return layout == IMAGE_LAYOUT_GCR400 || layout == IMAGE_LAYOUT_GCR800
                       ? NULL
                       : "this drive reads 400K and 800K disks only";
        default:
            return NULL;
        }
    }
    return NULL; // a drive the profile does not describe: the drive decides
}

static int do_insert_fd(const char *path, int preferred, int writable_flag) {
    // Writable unless explicitly 0; by default a medium's own write
    // protection (a MOOF capture's INFO flag) still holds.
    bool writable = (writable_flag != 0);
    bool honour_lock = writable_flag == FD_WRITABLE_DEFAULT;

    config_t *config = global_emulator;
    if (!config) {
        out_printf("fd insert: emulator config not initialized.\n");
        return -1;
    }
    int target = sys_fd_pick(config, preferred, "fd insert");
    if (target < 0)
        return -1;

    char err[256];
    // The drive's insert: a disk this machine ejected with its writes
    // continues where it was (media_ejected.h).
    image_t *disk = media_insert_open(
        config, path,
        &(image_open_opts_t){.kind = IMAGE_KIND_FLOPPY, .writable = writable, .honour_media_lock = honour_lock}, err,
        sizeof err);
    if (!disk) {
        out_printf("fd insert: %s\n", err);
        return -1;
    }
    // A disk the drive cannot read is refused, not inserted to be ejected.
    const char *unfit = fd_fit_refusal(config, target, image_layout(disk));
    if (unfit) {
        out_printf("fd insert: %s: %s.\n", path, unfit);
        image_close(disk);
        return -1;
    }

    // Register the image only once the drive has taken it.  This ignored the
    // insert's result and printed "inserted" whatever the drive said, so a
    // drive that refused left an orphan on the image list and a success claim.
    if (sys_fd_insert(config, target, disk) != 0) {
        out_printf("fd insert: machine.floppy.drive[%d] refused %s.\n", target, path);
        image_close(disk);
        return -1;
    }
    // The drive by its object path, 0-based like the path: the page's own
    // messages number drives from 1, and a bare "drive 0" read as another one.
    out_printf("fd insert: inserted %s into machine.floppy.drive[%d].\n", path, target);
    return 0;
}

// Attach a SCSI hard disk image. Delegates to system_attach_scsi_hd().
// Returns 0 on success, -1 on error.
static int do_attach_hd_on(struct scsi *bus, const char *path, int scsi_id) {
    if (scsi_id < 0 || scsi_id > 6) { // 7 is the initiator on every Mac bus
        out_printf("hd attach: invalid SCSI ID %d (expected 0..6)\n", scsi_id);
        return -1;
    }
    config_t *config = global_emulator;
    if (!config) {
        out_printf("hd attach: emulator not initialized.\n");
        return -1;
    }
    // Report what actually happened.  This returned 0 unconditionally, so
    // `attach_hd` on an unopenable file printed "Failed to open image" and then
    // answered true -- and once insert() started reporting its attach result,
    // a test could assert on a lie.
    return system_attach_scsi_hd(config, bus, path, scsi_id) ? 0 : -1;
}

// The parameters of object `o`: its entry in the running machine's
// description, by its canonical path (object_set_params_provider).
static const value_t *described_params(struct object *o) {
    config_t *cfg = global_emulator;
    if (!cfg || !cfg->desc)
        return NULL;
    char path[DESC_PATH_MAX];
    object_compute_path(o, path, sizeof path);
    desc_node_t *n = path[0] ? desc_find(cfg->desc, path) : NULL;
    return n ? desc_params(n) : NULL;
}

// Process start-up: the banner, the AppleTalk network and the description's
// parameter provider.
void system_init(void) {
    out_printf("Granny Smith build %s\n", build_id_get());

    // Built-in machine profiles are a static const array in machine.c
    // (machine_find / machine_list walk it) — no runtime registration needed.

    // The AppleTalk network: host state, one per process.  Machines plug into
    // it as they are built (atalk_conn_new) and never tear it down.
    appletalk_network_init();

    // An object's construction parameters read back as its attributes: its
    // entry in the running machine's description
    object_set_params_provider(described_params);
}

// The default AppleShare volume.  The platform names its path once, at
// startup, after system_init (the browser: /opfs/shared; headless:
// --shared-dir or $GS_SHARED_DIR), and the network publishes it then: a
// share is the network's, so it is there for every machine that plugs in.
// A failure is a logged warning, never a startup error -- a user who removed
// the directory still gets a running emulator.
#define GS_DEFAULT_SHARE_NAME "Shared"

void system_set_default_share(const char *path) {
    if (!path || !*path || atalk_afp_volume_find(GS_DEFAULT_SHARE_NAME) >= 0)
        return;
    if (mkdir(path, 0755) != 0 && errno != EEXIST) {
        LOG(1, "warning: default share: cannot create %s: %s", path, strerror(errno));
        return;
    }
    char err[192];
    if (atalk_afp_volume_add(GS_DEFAULT_SHARE_NAME, path, err, sizeof(err)) < 0)
        LOG(1, "warning: default share: %s", err);
}

// === Checkpoints of the running machine, and finding media ==================
//
// These are file work in the machine's checkpoint directory, the same on
// every platform, so they live here.  They used to exist only in em_main.c,
// with weak stubs that told headless "only supported in the WASM build" --
// untrue of everything but the browser trigger -- so no headless test could
// reach them.  The platform keeps the triggers (the page going hidden, the
// auto-checkpoint tick) and the heartbeat hook above.

#define QUICK_CHECKPOINT_PATH_MAX        512
#define QUICK_CHECKPOINT_MIN_INTERVAL_MS 750.0

static status_t checkpoint_save(const char *filename, checkpoint_kind_t kind, const char *publish_to);

static double g_last_quick_checkpoint_ms = 0.0;
static bool g_quick_verbose = false;
static bool g_quick_write_reported = false; // the write callback reported a failure itself
static char g_quick_final_path[QUICK_CHECKPOINT_PATH_MAX];

// Build "<machine_dir>/state.checkpoint" into out_path.  STATUS_E_NOENT
// when no machine dir is set, STATUS_E_RANGE when the path does not fit.
static status_t build_state_checkpoint_path(char *out_path, size_t out_len) {
    const char *dir = checkpoint_machine_dir();
    if (!dir)
        return STATUS_E_NOENT;
    int written = snprintf(out_path, out_len, "%s/state.checkpoint", dir);
    return (written > 0 && (size_t)written < out_len) ? STATUS_OK : STATUS_E_RANGE;
}

// The path of the machine's current valid quick checkpoint, in a static
// buffer, or NULL when there is none (or it is from another build).
const char *find_valid_checkpoint_path(void) {
    static char path_buf[QUICK_CHECKPOINT_PATH_MAX];
    if (build_state_checkpoint_path(path_buf, sizeof(path_buf)) != STATUS_OK)
        return NULL;
    struct stat st;
    if (stat(path_buf, &st) != 0)
        return NULL;
    // Reject checkpoints from a different build (incompatible state layout)
    if (!checkpoint_validate_build_id(path_buf))
        return NULL;
    return path_buf;
}

// Say that a quick checkpoint (an autosave) was not written: without it the
// page never learns, and a reload resumes an older state.  `error` is the
// reason in words.
static void quick_checkpoint_failed_event(const char *error) {
    char esc[256];
    if (json_escape(error ? error : "", esc, sizeof esc) < 0)
        snprintf(esc, sizeof esc, "the checkpoint could not be written");
    event_emitf(GS_EVENT_NOTIFY, "{\"event\":\"checkpoint_failed\",\"error\":\"%s\"}", esc);
}

// A quick checkpoint's failure in words.
static const char *quick_checkpoint_status_text(status_t rc) {
    switch (rc) {
    case STATUS_E_NOMEM:
        return "out of memory";
    case STATUS_E_IO:
        return "the file could not be written";
    default:
        return "the state could not be saved";
    }
}

status_t system_quick_checkpoint(const char *reason, bool verbose, bool rate_limit) {
    // No machine configured → nothing to save, like the idle and
    // no-directory cases below (a hidden tab before any boot lands here).
    scheduler_t *sched = system_scheduler();
    if (!sched) {
        if (verbose)
            out_printf("[checkpoint] no machine, nothing to save\n");
        return STATUS_OK;
    }

    // Skip checkpointing when the emulator is idle — nothing meaningful to save
    if (!scheduler_is_running(sched) && cpu_instr_count() == 0)
        return STATUS_OK;

    // No machine identity yet → nothing to save under.
    if (!checkpoint_machine_dir()) {
        if (verbose)
            out_printf("[checkpoint] no machine directory set, skipping quick checkpoint\n");
        return STATUS_OK;
    }

    double now = host_time_ms();
    if (rate_limit && g_last_quick_checkpoint_ms > 0.0) {
        double delta = now - g_last_quick_checkpoint_ms;
        if (delta >= 0.0 && delta < QUICK_CHECKPOINT_MIN_INTERVAL_MS)
            return STATUS_OK;
    }

    char final_path[QUICK_CHECKPOINT_PATH_MAX];
    char tmp_path[QUICK_CHECKPOINT_PATH_MAX];
    status_t rc = build_state_checkpoint_path(final_path, sizeof(final_path));
    if (rc != STATUS_OK)
        return rc;
    int wn = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", final_path);
    if (wn <= 0 || (size_t)wn >= sizeof(tmp_path))
        return STATUS_E_RANGE;

    // Settle the sprint counters so the checkpoint captures an exact
    // instruction count.  Not a stop: the machine's run state is saved as
    // it is, and no mode ends (the run-state event would otherwise report
    // a pause the user never asked for).
    cpu_reschedule(sched);

    // The previous save's write is still in flight on the I/O worker: the
    // buffer is its, and a save now would have nothing to save into.  Skip
    // (the rate limit already says "not yet").
    if (checkpoint_quick_in_flight())
        return STATUS_OK;

    // Serialise here (the guest state is this thread's); the write and the
    // rename over final_path run on the I/O worker, which reports through
    // system_quick_checkpoint_written -- or, without a worker, inline and
    // before system_checkpoint returns.
    g_quick_verbose = verbose;
    g_quick_write_reported = false;
    snprintf(g_quick_final_path, sizeof g_quick_final_path, "%s", final_path);
    rc = checkpoint_save(tmp_path, CHECKPOINT_KIND_QUICK, final_path);
    if (rc != STATUS_OK && g_quick_write_reported) {
        // The inline publish failed and its callback has already said so
        // (system_quick_checkpoint_written): report it once.
        unlink(tmp_path);
        return rc;
    }
    if (rc != STATUS_OK) {
        LOG_ALERT("checkpoint (%s) failed: %s (status %d, %s)", reason ? reason : "background",
                  quick_checkpoint_status_text(rc), rc, tmp_path);
        unlink(tmp_path);
        if (verbose)
            out_printf("[checkpoint] quick checkpoint failed (%s)\n", reason ? reason : "background");
        else
            // An autosave (an explicit snapshot answers its caller instead).
            quick_checkpoint_failed_event(quick_checkpoint_status_text(rc));
        return rc;
    }
    g_last_quick_checkpoint_ms = now;
    return STATUS_OK;
}

// Whether the last quick checkpoint's publish failed (the write runs after
// system_quick_checkpoint returned; system_background_checkpoint answers
// with it).
static bool g_quick_publish_failed = false;

// The quick save's publish ended (emulator thread; checkpoint_set_publish's
// callback): the checkpoint_saved event goes out here.
static void system_quick_checkpoint_written(bool ok, double ms, const char *error) {
    g_quick_publish_failed = !ok;
    if (ok) {
        event_emitf(GS_EVENT_NOTIFY, "{\"event\":\"checkpoint_saved\",\"elapsed_ms\":%.2f}", ms);
        if (g_quick_verbose)
            out_printf("Checkpoint saved to %s (%.2f ms)\n", g_quick_final_path, ms);
    } else {
        g_quick_write_reported = true;
        LOG_ALERT("checkpoint write failed: %s (%s)", error ? error : "?", g_quick_final_path);
        out_printf("[checkpoint] quick checkpoint write failed: %s\n", error ? error : "?");
        // The write runs after the caller had its answer: say it, always.
        quick_checkpoint_failed_event(error ? error : "the file could not be written");
    }
}

int system_background_checkpoint(const char *reason) {
    // A snapshot promises a complete file when it returns: let a publish in
    // flight land first, save, and wait for this one's publish too.
    checkpoint_quick_wait();
    g_quick_publish_failed = false;
    status_t rc = system_quick_checkpoint(reason ? reason : "manual", true, false);
    checkpoint_quick_wait();
    // The file is complete only if its publish worked too: a write that
    // failed on the I/O worker is no snapshot.
    return rc == STATUS_OK && !g_quick_publish_failed ? 0 : -1;
}

// True when `path` is the delta or journal of an image the machine holds
// open: clearing must not pull a live file from under it.
typedef struct {
    const char *path;
    bool hit;
} in_use_t;

static void in_use_one(struct object *node, image_t *img, void *ud) {
    (void)node;
    in_use_t *u = ud;
    if ((image_get_delta_path(img) && strcmp(image_get_delta_path(img), u->path) == 0) ||
        (image_get_journal_path(img) && strcmp(image_get_journal_path(img), u->path) == 0))
        u->hit = true;
}

static bool image_file_in_use(const char *path) {
    in_use_t u = {.path = path};
    if (global_emulator)
        image_objects_each_held(in_use_one, &u);
    return u.hit;
}

// Clear checkpoint files inside the current machine directory: drops
// state.checkpoint, any leftover *.tmp, and (defensive) any legacy
// sequence-numbered *.checkpoint / *.pending / *.complete files, plus the
// image deltas and journals of the discarded state: a delta the checkpoint
// no longer refers to can never be reached again, and each session left
// one behind, a disk-sized file the browser's site data hid (#149).  The
// machine directory itself is left in place.
static int clear_checkpoint_files(void) {
    const char *dir_path = checkpoint_machine_dir();
    if (!dir_path)
        return 0;
    DIR *dir = opendir(dir_path);
    if (!dir)
        return 0;
    struct dirent *entry;
    int removed = 0;
    char path[QUICK_CHECKPOINT_PATH_MAX];
    while ((entry = readdir(dir)) != NULL) {
        const char *name = entry->d_name;
        if (!name || name[0] == '.')
            continue;
        bool match = false;
        if (strcmp(name, "state.checkpoint") == 0)
            match = true;
        else if (path_has_suffix(name, ".tmp"))
            match = true;
        else if (path_has_suffix(name, ".checkpoint"))
            match = true; // legacy
        else if (strstr(name, ".complete") || strstr(name, ".pending"))
            match = true; // legacy
        else if (path_has_suffix(name, ".delta") || path_has_suffix(name, ".journal"))
            match = true; // an image delta or journal, unless still open below
        if (match) {
            // A path cut short names some other file: never unlink that
            if (!path_join(path, sizeof(path), dir_path, name))
                continue;
            if (image_file_in_use(path))
                continue;
            if (unlink(path) == 0)
                removed++;
        }
    }
    closedir(dir);
    return removed;
}

int system_checkpoint_clear(void) {
    int removed = clear_checkpoint_files();
    out_printf("Cleared %d checkpoint file(s)\n", removed);
    return 0;
}

int system_register_machine(const char *machine_id, const char *created) {
    if (!machine_id || !created)
        return -1;
    int rc = checkpoint_machine_set(machine_id, created);
    if (rc != 0)
        out_printf("register_machine: failed to set %s-%s\n", machine_id, created);
    return rc == 0 ? 0 : -1;
}

// Find a mountable media file in a directory: walks `dir_path`, picks the
// first regular file recognised as a floppy image, optionally copies it to
// `dest`, and prints its path.  Returns 0 on success, non-zero on "no media
// found" / IO error.  The web frontend runs it after an archive extraction
// (FS.readdir from the main thread is broken with WasmFS pthreads, so this
// runs on the worker).
int system_find_media(const char *dir_path, const char *dest) {
    DIR *dir = opendir(dir_path);
    if (!dir) {
        out_printf("find-media: cannot open '%s': %s\n", dir_path, strerror(errno));
        return 1;
    }

    struct dirent *entry;
    char found_path[1024] = {0};
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] == '.')
            continue;
        char full[1024];
        if (!path_join(full, sizeof(full), dir_path, entry->d_name))
            continue; // too long to name exactly
        struct stat st;
        if (stat(full, &st) != 0 || !S_ISREG(st.st_mode))
            continue;
        // Try as floppy image
        image_t *img = image_open_readonly(full);
        if (img) {
            bool is_floppy = (image_layout(img) != IMAGE_LAYOUT_NONE);
            image_close(img);
            if (is_floppy) {
                snprintf(found_path, sizeof(found_path), "%s", full);
                break;
            }
        }
    }
    closedir(dir);

    if (!found_path[0])
        return 1;

    // Optionally copy to dest
    if (dest) {
        FILE *fin = fopen(found_path, "rb");
        if (!fin)
            return 1;
        FILE *fout = fopen(dest, "wb");
        if (!fout) {
            fclose(fin);
            return 1;
        }
        char buf[65536];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), fin)) > 0) {
            if (fwrite(buf, 1, n, fout) != n) {
                fclose(fin);
                fclose(fout);
                return 1;
            }
        }
        fclose(fin);
        fclose(fout);
    }

    out_printf("%s\n", found_path);
    return 0;
}

// The object at `path` (an entry of a collection included), or NULL.
static struct object *path_object(const char *path) {
    node_t n = object_resolve(object_root(), path);
    if (!node_valid(n))
        return NULL;
    if (!n.member)
        return n.obj;
    if (n.member->kind != MK_CHILD)
        return NULL;
    value_t v = node_get(n);
    struct object *o = v.kind == VK_OBJECT ? v.obj : NULL;
    value_free(&v);
    return o;
}

// The build parameters a description gives (a boot's build and a restore's
// dry run alike).
static machine_build_params_t build_params(const hw_profile_t *profile, machine_desc_t *desc,
                                           const machine_resources_t *res, machine_slots_t *slots) {
    const desc_node_t *root = desc_root(desc);
    return (machine_build_params_t){.profile = profile,
                                    .desc = desc,
                                    .ram_kb = (uint32_t)desc_int(root, "ram_kb", 0),
                                    .floppies = (int)desc_int(root, "floppies", 0),
                                    .rom = res->rom,
                                    .slots = slots};
}

// The description follows the machine once it is built: each object the
// build made is its entry, by its path, with its class and parameters, and
// each bay's entry names the class of the object it is.
static bool describe_built(config_t *cfg) {
    if (!machine_build_describe(cfg))
        return false;
    // The bays: entries of the objects they are
    machine_storage_dev_t bays[MACHINE_STORAGE_MAX];
    int nb = machine_desc_bays(cfg->desc, bays, MACHINE_STORAGE_MAX);
    for (int i = 0; i < nb; i++) {
        struct object *o = path_object(bays[i].bay);
        const class_desc_t *cls = o ? object_class(o) : NULL;
        if (cls && cls->name)
            desc_set_class(desc_find(cfg->desc, bays[i].bay), cls->name);
    }
    return true;
}

void system_describe_rom(machine_desc_t *d, const rom_image_t *rom) {
    uint64_t crc = codec_crc64(0, rom->data, rom->size);
    char cid[ROM_CONTENT_ID_MAX], hex[17];
    rom_content_id(cid, sizeof cid, rom->size, crc);
    snprintf(hex, sizeof hex, "%016llx", (unsigned long long)crc);
    rom_identity_t id;
    rom_identify_data(rom->data, (uint32_t)rom->size, &id);
    value_map_builder_t *b = val_map_new();
    val_map_put(b, "id", val_str(cid));
    val_map_put(b, "size", val_int((int64_t)rom->size));
    val_map_put(b, "crc64", val_str(hex));
    val_map_put(b, "checksum", val_str(id.id));
    val_map_put(b, "path", val_str(rom->path ? rom->path : ""));
    val_map_put(b, "path2", val_str(rom->path2 ? rom->path2 : ""));
    desc_set(desc_root(d), "rom", val_map_finish(b));
}

const char *system_hd_eject_refusal(void) {
    config_t *cfg = global_emulator;
    if (!cfg || !scheduler_instr_count(cfg->scheduler))
        return NULL;
    return "the machine has started, and the guest may be using this disk: shut the machine down first";
}

bool system_path_holds_rom(const char *path) {
    config_t *cfg = global_emulator;
    if (!cfg || !cfg->desc || !path || !*path)
        return false;
    const value_t *rom = desc_get(desc_root(cfg->desc), "rom");
    static const char *const keys[] = {"path", "path2"};
    size_t n = strlen(path);
    while (n > 1 && path[n - 1] == '/')
        n--; // "/opfs/images/rom/" holds what "/opfs/images/rom" does
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++) {
        const value_t *v = value_map_get(rom, keys[i]);
        char abs[VFS_PATH_MAX];
        if (!v || v->kind != VK_STRING || !v->s || !v->s[0] || vfs_normalise_path(v->s, abs, sizeof abs) < 0)
            continue;
        // The file itself, or a folder above it.
        if (strncmp(abs, path, n) == 0 && (abs[n] == '\0' || abs[n] == '/' || (n == 1 && path[0] == '/')))
            return true;
    }
    return false;
}

// The bracket around every machine teardown: stop the scheduler so no device
// callback fires mid-teardown, drop the debugger, then the engine destroys
// what it built, each object's destroy freeing what its construct made (the
// family's private state with it).  Tolerates a partially-constructed
// machine.
static void machine_teardown_bracket(config_t *cfg) {
    if (cfg->scheduler)
        scheduler_stop(cfg->scheduler);
    if (cfg->debugger) {
        debug_cleanup(cfg->debugger);
        cfg->debugger = NULL;
    }
    // What the build engine made, after the family's own teardown; the
    // family's state is the engine's then (its objects' destroy frees it)
    if (cfg->machine)
        machine_build_destroy(cfg);
}

// Create an emulator instance for the given machine profile: allocate the
// config_t, wire the machine descriptor, and build it (machine_build).
config_t *system_create(const hw_profile_t *profile, machine_desc_t *desc, const machine_resources_t *res,
                        checkpoint_t *checkpoint) {
    // Refused in every build (a plain assert is compiled out of the shipped
    // one): a machine has a profile, a description and its ROM.
    if (!profile || !profile->family || !res || !res->rom.data || !res->rom.size) {
        LOG(0, "Error: system_create: no profile or no ROM to build from");
        desc_free(desc);
        return NULL;
    }
    if (!desc)
        return NULL;
    // One machine at a time: the running one was destroyed first
    // (system_replace_begin), and this one is built as the running machine.
    GS_ASSERTF(global_emulator == NULL, "system_create: a machine is running");

    config_t *cfg = malloc(sizeof(config_t));
    machine_slots_t *slots = malloc(sizeof *slots);
    if (!cfg || !slots) {
        free(cfg);
        free(slots);
        desc_free(desc);
        return NULL;
    }
    memset(cfg, 0, sizeof(config_t));
    cfg->machine = profile;
    // What the machine is -- the model, the RAM, the storage, the slots --
    // is its description, on a restore as on a boot
    cfg->desc = desc;
    machine_build_params_t params = build_params(profile, desc, res, slots);
    if (params.ram_kb == 0 || !machine_desc_slots(desc, res, slots)) {
        LOG(0, "Error: the description's %s is malformed", params.ram_kb == 0 ? "RAM size" : "slot table");
        free(slots);
        desc_free(desc);
        free(cfg);
        return NULL;
    }

    // The machine being built is the running machine: there is no other.
    // Until system_create returns, the accessors refuse it (s_building).
    global_emulator = cfg;
    s_building = true;

    // Build the machine (machine_build.h): the family's objects and its own
    // construct, in place under `machine`.  A non-zero return means the
    // machine could not be built (an allocation failure, a resource gone);
    // tear down whatever was made and report the failure, leaving no
    // machine.  Every teardown tolerates a partially-constructed machine,
    // which is what makes this safe here.
    // A restore's media are built with the machine, from the description;
    // a consolidated checkpoint fills a read-only one from its files
    image_build_restore_from(checkpoint);
    int built = machine_build(cfg, checkpoint != NULL, profile->family, &params);
    image_build_restore_from(NULL);
    free(slots); // the buses copied their seats, the cards their ROMs
    if (built == 0 && !describe_built(cfg)) {
        LOG(0, "Error: out of memory describing %s", profile->name);
        built = -1;
    }
    if (built != 0) {
        LOG(0, "Error: failed to construct %s", profile->name);
        s_building = false;
        system_destroy(cfg);
        return NULL;
    }

    // Bind the main-CPU debug seam to whichever core the family built.
    switch (cpu_arch_for_model(profile->cpu_model)) {
    case CPU_ARCH_M68K:
        if (cfg->cpu)
            cfg->cpu_dbg = cpu_debug_if(cfg->cpu);
        break;
    case CPU_ARCH_PPC:
        if (cfg->ppc)
            cfg->cpu_dbg = ppc_debug_if(cfg->ppc);
        break;
    }

    // The `machine.input` object (keyboard and mouse), per machine.  After
    // the build because it wants the scheduler, and says whether the
    // machine has an ADB bus.
    cfg->host_input = host_input_init(cfg, cfg->scheduler);
    // `machine.screen`, per machine: the display the user sees.
    cfg->screen = screen_init(cfg);

    // A restore: the machine is built; load every part over it.  The event
    // queue is the scheduler's block, so nothing that loads may post or cancel
    // an event (it would land in, or be lost from, the queue the scheduler
    // loads).
    if (checkpoint) {
        scheduler_freeze_queue(cfg->scheduler, true);
        machine_load_blocks(cfg, checkpoint);
        scheduler_freeze_queue(cfg->scheduler, false);
        // Nothing runs after the loads: every receiver's copy of a line is
        // its own saved state (consistency.h)
        if (!checkpoint_has_error(checkpoint))
            consistency_check(cfg, "load");
    } else
        consistency_check(cfg, "power_on");

    s_building = false;
    return cfg;
}

// The indexed nodes the build made (scsi[n], pci_bridge[n]), the last made
// first; their entries are the engine's.
static void machine_nodes_destroy(config_t *cfg) {
    for (int i = cfg->n_indexed - 1; i >= 0; i--)
        object_destroy(&cfg->indexed[i].node);
    cfg->n_indexed = 0;
}

// Set from the start of a replace (system_replace_begin) until it ends in
// an install or a failure: what outlives a replace -- a recording -- is kept
// through the destroy of the old machine and of a new one that failed.
static bool s_replacing;

// Point everything that names the machine at nothing: after a destroy with
// no machine in its place.
static void system_forget_machine(void) {
    GS_ASSERT(global_emulator == NULL);
    memory_map_select(NULL);
    // The machine container shows the bare "machine" segment again.
    machine_set_active_label(NULL);
}

// One machine at a time: a boot or a load that has validated everything it
// can without a machine announces the replace, then destroys the running
// machine before it builds the new one.  Nothing is built beside a running
// machine, so nothing it holds -- its disks' deltas, its AppleTalk names --
// can be touched by a build that then fails.
void system_replace_begin(void) {
    s_replacing = true;
    config_t *old = global_emulator;
    if (!old) {
        // A first boot, or one after a shut-down: a new epoch all the same
        log_epoch_begin();
        return;
    }
    event_emitf(GS_EVENT_STATE, "{\"event\":\"machine_replacing\"}");
    // A run in progress ends first, so its mode_ended event goes out while
    // the machine still exists; a background checkpoint's write in flight
    // lands before the machine goes.
    if (old->scheduler)
        scheduler_stop(old->scheduler);
    checkpoint_quick_wait();
    system_destroy(old);
    system_forget_machine();
    // The old machine's paths are gone: records from here on are a new
    // epoch's (log.h), after the machine_replacing event on the same ring
    log_epoch_begin();
}

// A replace whose build failed after the running machine was destroyed:
// there is no machine, as after a shut-down, and the services that kept
// their state across the replace release it.
void system_replace_failed(void) {
    s_replacing = false;
    system_forget_machine();
    recorder_machine_gone();
    LOG(0, "No machine: the replacement could not be built");
    event_emitf(GS_EVENT_STATE, "{\"event\":\"machine_shut_down\"}");
}

// Announce a built machine: the running machine was built in place
// (system_create); what names it from outside the tree changes here.
// A host-observed boolean of the machine's device with `role`: its `attr`
// (false when the machine has no such device).
static bool host_observed(const char *role, const char *attr) {
    struct object *o = machine_find_role_node(role, 0);
    const member_t *m = o ? class_find_member(object_class(o), attr) : NULL;
    if (!m)
        return false;
    value_t v = object_attr_get(o, m);
    bool on = v.kind == VK_BOOL && v.b;
    value_free(&v);
    return on;
}

void system_install(config_t *cfg, bool restored, const struct host_pacing *pacing) {
    GS_ASSERT(global_emulator == cfg);
    s_replacing = false;
    memory_map_select(cfg->memory_map);

    // Label the machine container node with the active model name so the
    // SYSTEM tab shows "Macintosh IIcx" rather than the bare "machine"
    // segment.
    machine_set_active_label(cfg->machine->name);
    // The new machine takes the AppleTalk cable.  The one it replaced came
    // off it when it was destroyed, its sessions closing as a server sees a
    // Mac vanish; the network itself is untouched.
    atalk_conn_plug(machine_find_role("appletalk", 0));

    // Stamp out a manifest documenting what was set up -- on a restore too:
    // a checkpoint opened from a file becomes this directory's machine, and
    // the Checkpoints panel reads its model from here (it read "unknown" for
    // a Save State opened in a fresh browser).  Purely informational;
    // failure is non-fatal.
    if (checkpoint_machine_dir())
        checkpoint_machine_write_manifest(cfg);

    // A new machine is running: machine.boot and checkpoint.load both end here
    // (machine.restart builds nothing).  The page reloads its object trees on this.
    // The machine runs as the host says from its first frame: a machine is
    // built at the default pacing and given the host's here.
    scheduler_apply_pacing(cfg->scheduler, pacing);
    scheduler_announce_speed(cfg->scheduler);
    event_emitf(GS_EVENT_STATE, "{\"event\":\"machine_booted\",\"model\":\"%s\",\"restored\":%s}",
                cfg->machine->id ? cfg->machine->id : "", restored ? "true" : "false");
    platform_machine_attached();
    // Host-observed state is pulled now, from the new machine's objects: its
    // devices push only a run-time change, never from a constructor or a
    // load.  A machine without the device states it off.
    platform_video_in_state(host_observed("video_in", "capturing"));
    platform_audio_in_state(host_observed("audio_in", "listening"));
    // A recording carries on over the new machine: a cut, or its next segment
    recorder_machine_attached(restored);
}

// Shut the active machine down (system.h): the destroy step of a replace
// with nothing built after it.  Everything system_install pointed at the
// machine is pointed at nothing, so the core is as it was before the first
// boot.
bool system_shut_down(void) {
    config_t *old = global_emulator;
    if (!old)
        return false;
    // A run in progress ends first, so its mode_ended event goes out while
    // the machine still exists (a stop between frames reports at once).
    if (old->scheduler)
        scheduler_stop(old->scheduler);
    // A background checkpoint's write in flight lands before the machine goes.
    checkpoint_quick_wait();

    // system_destroy clears the active-machine pointer.  Teardown unplugs it
    // from the AppleTalk cable and drops its object tree (the build engine,
    // debug_cleanup).
    system_destroy(old);
    system_forget_machine();

    LOG(2, "Machine shut down");
    event_emitf(GS_EVENT_STATE, "{\"event\":\"machine_shut_down\"}");
    return true;
}

// Destroy an emulator instance: call machine teardown and free all resources.
void system_destroy(config_t *config) {
    if (!config)
        return;
    // system_create sets the machine before anything else, so a config
    // without one is corrupt: its teardown cannot be found.
    GS_ASSERTF(config->machine != NULL, "system_destroy: config has no machine");

    // There is one machine at a time, and this is it (or a build of it that
    // failed).
    GS_ASSERT(global_emulator == config);

    // The machine going with nothing in its place (quit, shut down) ends a
    // recording: the file is finalised while the machine still exists.  A
    // replace keeps it: the recording carries on over the next machine, or
    // ends when the replace fails (system_replace_failed).
    if (!s_replacing)
        recorder_machine_gone();

    // The keyboard object goes with the root teardown: it is per machine, and
    // any typing still paced out on the scheduler is aimed at a machine that
    // is about to stop existing.
    host_input_delete(config->host_input);
    config->host_input = NULL;
    screen_delete(config->screen);
    config->screen = NULL;

    // Delegate machine-specific teardown to the profile
    machine_teardown_bracket(config);

    // The images the bays held go with the machine: their objects released
    // them, and they close now that nothing else of it is left.  The ejected
    // media's deltas stay in the machine directory.
    image_objects_close_released();

    // The process-global pointer dies with the config it names: it is read
    // from roughly sixty places (system_scheduler, system_cpu, system_memory,
    // system_is_initialized, machine.c's attribute getters), which must not
    // be left pointing at freed memory.
    global_emulator = NULL;

    machine_nodes_destroy(config);
    consistency_free(config);
    desc_free(config->desc);
    free(config);
}

// Open `path` as a medium of `kind` and fill in `slot` (see the header).
bool system_media_open(image_kind_t kind, const char *path, media_slot_t *slot) {
    *slot = (media_slot_t){0};
    if (!path || !*path) {
        out_printf("Cannot attach: no image path\n");
        return false;
    }
    char err[256];
    if (kind == IMAGE_KIND_PROFILE) {
        slot->img = media_insert_open(
            global_emulator, path, &(image_open_opts_t){.kind = IMAGE_KIND_PROFILE, .writable = true}, err, sizeof err);
        if (!slot->img)
            out_printf("Failed to open ProFile image: %s\n", err);
        return slot->img != NULL;
    }
    if (kind == IMAGE_KIND_CD) {
        // The drive is the one the machine's profile declares for its CD bay.
        const struct scsi_cd_drive *drive = global_emulator ? global_emulator->machine->cdrom_drive : NULL;
        if (!drive) {
            out_printf("Cannot attach a CD-ROM: this machine takes no CD-ROM drive\n");
            return false;
        }
        // A CD-ROM medium is always read-only (image_open_kind).
        slot->img = image_open_kind(path, &(image_open_opts_t){.kind = IMAGE_KIND_CD}, err, sizeof err);
        if (!slot->img) {
            out_printf("Failed to open CD-ROM image: %s\n", err);
            return false;
        }
        // The attach names the medium a CD-ROM, whatever its size says.  Say
        // so when the size is a floppy's: the caller may have picked the
        // wrong file.
        if (image_layout(slot->img) != IMAGE_LAYOUT_NONE)
            LOG(1, "%s: floppy-sized image attached as a CD-ROM", path);
        // A CD-ROM drive presents 2048-byte logical blocks — that is the Mode 1
        // sector, not a property of the disc — so serve every disc at 2048 and let
        // the guest ask for anything else.  A host that wants 512-byte addressing
        // issues MODE SELECT with a block descriptor, which scsi_cdrom_mode_select
        // already honours; A/UX does exactly that when it mounts its install CD.
        //
        // Do NOT adopt the sbBlkSize the disc's Driver Descriptor Map records
        // (block 0, 'ER' signature, bytes 2-3).  That field is the unit the
        // PARTITION MAP is addressed in — 512 on an HFS disc, including a raw hard
        // disk image burned to CD — and not the drive's block length.  Conflating
        // the two hands the Apple CD-ROM driver a 512-byte device when it is
        // addressing 2048-byte sectors, so every sector number it computes lands a
        // quarter of the way into the disc: it reads byte 8192 looking for the
        // ISO 9660 descriptor at sector 16, never finds the partition map, and the
        // Finder offers to initialize the disc.  Mapping the map's 512-byte units
        // onto 2048-byte sectors is the driver's job, and it does it in software.
        slot->scsi_type = scsi_dev_cdrom;
        slot->block_size = drive->block_size;
        slot->read_only = true;
        snprintf(slot->vendor, sizeof(slot->vendor), "%s", drive->vendor);
        snprintf(slot->product, sizeof(slot->product), "%s", drive->product);
        snprintf(slot->revision, sizeof(slot->revision), "%s", drive->revision);
        // The drive it lands in may be a configured model other than the
        // profile's (system_media_attach_scsi_bus), so the line names the disc.
        out_printf("Attaching SCSI CD-ROM: %s (size: %llu bytes, %u-byte blocks)\n", path,
                   (unsigned long long)disk_size(slot->img), slot->block_size);
        return true;
    }
    // The bay's insert: a disk this machine ejected with its writes continues
    // where it was (media_ejected.h), wrapped as it was.
    slot->img = media_insert_open(global_emulator, path, &(image_open_opts_t){.kind = IMAGE_KIND_HD, .writable = true},
                                  err, sizeof err);
    if (!slot->img) {
        out_printf("Failed to open image: %s\n", err);
        return false;
    }
    // An HFS volume with no driver in front of it (a bare volume, or a
    // partition map without a driver partition) is invisible to the ROM's
    // SCSI boot code; present it behind a synthesised map and the GSDisk
    // driver instead.  The file itself is untouched.
    int wrapped = image_wrap_volume(slot->img);
    if (wrapped < 0) {
        out_printf("Failed to wrap volume: %s\n", path);
        image_close(slot->img);
        slot->img = NULL;
        return false;
    }
    if (wrapped == IMAGE_WRAP_BARE)
        out_printf("%s: bare HFS volume — wrapped with a partition map and the GSDisk driver\n", path);
    else if (wrapped == IMAGE_WRAP_DRIVERLESS)
        out_printf("%s: partitioned disk without a driver — its HFS partition wrapped with a partition map and the "
                   "GSDisk driver\n",
                   path);
    uint64_t sz = disk_size(slot->img);
    // Find the closest drive model from the catalog
    const struct drive_model *best = drive_catalog_find_closest(sz);
    if (!best) {
        LOG(0, "system_media_open: drive catalog is empty; cannot attach %s", path);
        image_close(slot->img);
        slot->img = NULL;
        return false;
    }
    LOG(2, "Attaching SCSI drive: %s as %s %s (size: %llu bytes)", path, best->vendor, best->product,
        (unsigned long long)sz);
    slot->scsi_type = scsi_dev_hd;
    slot->block_size = 512;
    slot->read_only = false;
    snprintf(slot->vendor, sizeof(slot->vendor), "%s", best->vendor);
    snprintf(slot->product, sizeof(slot->product), "%s", best->product);
    snprintf(slot->revision, sizeof(slot->revision), "%s", best->revision);
    return true;
}

// Add a SCSI hard disk to the configuration, on a NAMED bus.  Every
// Macintosh has exactly one SCSI bus a guest can see, so nearly every caller
// passes the machine's `scsi` bus.  The Apple Network Servers are the first machines
// with more than one:
// two fast/wide 53C825A channels carrying the backplane's bays between
// them, `machine.board.pci_bridge[0].scsi[0].bus` and `scsi[1].bus`.  Passing
// the bus explicitly is what lets the second bus's `attach_hd` mean what it
// says.
//
// A NULL bus is refused: the Lisa has no SCSI at all, and `hd=` on a Lisa
// used to hand NULL to scsi_add_device and crash the harness.
static bool attach_scsi_image(struct config *config, struct scsi *bus, image_kind_t kind, const char *what,
                              const char *filename, int scsi_id) {
    if (!bus) {
        out_printf("Cannot attach %s%s: this machine has no SCSI bus\n", what, filename);
        return false;
    }
    media_slot_t slot;
    if (!system_media_open(kind, filename, &slot))
        return false;
    slot.unit = scsi_id;
    if (system_media_attach_scsi_bus(config, bus, &slot) != 0) {
        image_close(slot.img);
        return false;
    }
    return true;
}

bool system_attach_scsi_hd(struct config *restrict config, struct scsi *bus, const char *filename, int scsi_id) {
    return attach_scsi_image(config, bus, IMAGE_KIND_HD, "", filename, scsi_id);
}

// Attach a SCSI CD-ROM on a named bus, in the drive the machine has there
// (the profile's model unless the configuration chose another); see
// system_attach_scsi_hd.
bool system_attach_scsi_cdrom(struct config *restrict config, struct scsi *bus, const char *filename, int scsi_id) {
    return attach_scsi_image(config, bus, IMAGE_KIND_CD, "CD-ROM ", filename, scsi_id);
}

// === Media attach ===========================================================

// Attach one opened medium to a SCSI bus (see the header): a machine may
// have more than one visible bus, and a SCSI id does not identify a device
// on its own there (the Network Servers' two fast/wide channels).
int system_media_attach_scsi_bus(config_t *cfg, struct scsi *bus, const media_slot_t *slot) {
    (void)cfg;
    if (!bus)
        return -1;
    // A CD-ROM drive is construction: a hard disk cannot replace one, or the
    // next checkpoint would hold a bus no restore of this machine can rebuild.
    if (slot->scsi_type != scsi_dev_cdrom && slot->unit >= 0 && scsi_device_is_cd_drive(bus, (unsigned)slot->unit)) {
        out_printf("Cannot attach %s at SCSI id %d: that is a CD-ROM drive (insert a CD there instead)\n",
                   slot->img ? image_get_filename(slot->img) : "the image", slot->unit);
        return -1;
    }
    // A disc goes into the drive that is there: a CD-ROM drive seated at power-on
    // keeps its own model (a storage entry's "model" may differ from the
    // profile's default that system_media_open filled in).
    const scsi_cd_drive_t *seated = NULL;
    if (slot->scsi_type == scsi_dev_cdrom && slot->unit >= 0)
        seated = scsi_cd_drive_at(bus, (unsigned)slot->unit);
    if (seated) {
        scsi_add_device(bus, slot->unit, seated->vendor, seated->product, seated->revision, slot->img, scsi_dev_cdrom,
                        seated->block_size, true);
        return 0;
    }
    scsi_add_device(bus, slot->unit, slot->vendor, slot->product, slot->revision, slot->img,
                    (enum scsi_device_type)slot->scsi_type, slot->block_size, slot->read_only);
    return 0;
}

// === Machine-level insert ===================================================
//
// One verb for "put this disk in that bay", whatever bus the bay is on: the
// bay object's own insert, found by the bay's path.

image_t *system_media_image_scsi_bus(struct scsi *bus, int unit) {
    return (bus && unit >= 0 && unit <= 6) ? scsi_device_image(bus, (unsigned)unit) : NULL;
}

bool system_media_present_scsi_bus(struct scsi *bus, int unit) {
    return system_media_image_scsi_bus(bus, unit) != NULL;
}

int system_media_eject_scsi_bus(struct scsi *bus, int unit) {
    if (!bus || unit < 0 || unit > 6)
        return -1;
    int rc = scsi_eject_device(bus, unit);
    return rc == 1 ? 0 : rc == -2 ? -2 : -1;
}

// Call method `name` of the object at `path` with `argc` arguments; the
// result is the method's (an error value when there is no such method).
static value_t bay_call(const char *path, const char *name, int argc, const value_t *argv) {
    char at[MACHINE_STORAGE_BAY_MAX + 32];
    snprintf(at, sizeof at, "%s.%s", path, name);
    node_t n = object_resolve(object_root(), at);
    if (!node_valid(n) || !n.member || n.member->kind != MK_METHOD)
        return val_err("%s has no %s", path, name);
    return node_call(n, argc, argv);
}

// Attribute `name` of the object at `path` (VK_NONE when it has none).
static value_t bay_attr(const char *path, const char *name) {
    char at[MACHINE_STORAGE_BAY_MAX + 32];
    snprintf(at, sizeof at, "%s.%s", path, name);
    node_t n = object_resolve(object_root(), at);
    if (!node_valid(n) || !n.member || n.member->kind != MK_ATTR)
        return val_none();
    return node_get(n);
}

// Whether a call's result says it did what it was asked: an error, or a
// false, is a refusal (a method with no result reports through its error).
static bool bay_call_ok(value_t r, char *err, size_t errlen, const char *who) {
    bool ok = r.kind != VK_ERROR && !(r.kind == VK_BOOL && !r.b);
    if (!ok)
        snprintf(err, errlen, "%s", r.kind == VK_ERROR && r.err ? r.err : who);
    value_free(&r);
    return ok;
}

struct object *system_bay_insert(config_t *cfg, const media_bay_t *bay, bool cdrom, const char *path, char *err,
                                 size_t errlen) {
    const char *who = bay->label ? bay->label : bay->path;
    if (!cfg || !cfg->machine) {
        snprintf(err, errlen, "no machine is running");
        return NULL;
    }
    if (!path || !*path) {
        snprintf(err, errlen, "cannot open '': no image path");
        return NULL;
    }
    struct object *o = path_object(bay->path);
    if (!o) {
        // No device in that bay yet: a SCSI bus adds one with its attach
        // verb, which makes the bay a bay of the description
        const char *dev = strstr(bay->path, ".device[");
        int unit = -1;
        if (!dev || sscanf(dev, ".device[%d]", &unit) != 1) {
            snprintf(err, errlen, "%s: no such bay", bay->path);
            return NULL;
        }
        char bus[MACHINE_STORAGE_BAY_MAX];
        snprintf(bus, sizeof bus, "%.*s", (int)(dev - bay->path), bay->path);
        value_t args[2] = {val_str(path), val_int(unit)};
        value_t r = bay_call(bus, cdrom ? "attach_cdrom" : "attach_hd", 2, args);
        value_free(&args[0]);
        char why[160];
        snprintf(why, sizeof why, "%s cannot take '%s'", who, path);
        if (!bay_call_ok(r, err, errlen, why))
            return NULL;
        o = path_object(bay->path);
        if (!o)
            snprintf(err, errlen, "%s: attached, but no bay holds the image", bay->path);
        return o;
    }
    value_t present = bay_attr(bay->path, "present");
    bool occupied = present.kind == VK_BOOL && present.b;
    value_free(&present);
    if (occupied) {
        snprintf(err, errlen, "%s is occupied; eject it first", who);
        return NULL;
    }
    // The bay takes what its configuration says: a hard disk or a CD-ROM
    value_t type = bay_attr(bay->path, "type");
    const char *t = type.kind == VK_STRING ? type.s
                    : type.kind == VK_ENUM && type.enm.idx >= 0 && (size_t)type.enm.idx < type.enm.n_table
                        ? type.enm.table[type.enm.idx]
                        : NULL;
    bool mismatch = t && ((cdrom && strcmp(t, "hd") == 0) || (!cdrom && strcmp(t, "cd") == 0));
    value_free(&type);
    if (mismatch) {
        snprintf(err, errlen, "%s takes %s", who, cdrom ? "a hard disk, not a CD-ROM" : "a CD-ROM, not a hard disk");
        return NULL;
    }
    value_t arg = val_str(path);
    value_t r = bay_call(bay->path, "insert", 1, &arg);
    value_free(&arg);
    char why[160];
    snprintf(why, sizeof why, "%s cannot take '%s'", who, path);
    return bay_call_ok(r, err, errlen, why) ? o : NULL;
}

// The ROM file(s) last found to hold the running ROM (rom_hint_holds): the
// paths, the ROM's CRC-64 and size, and each file's size and modification
// time when it was read.
static struct {
    char *path, *path2;
    uint64_t crc;
    size_t size;
    struct stat st, st2;
} s_rom_hint;

// True when `path` is still the file `was` describes (same size and time).
static bool rom_hint_unchanged(const char *path, const struct stat *was) {
    struct stat st;
    return stat(path, &st) == 0 && st.st_size == was->st_size && st.st_mtime == was->st_mtime;
}

// Whether the files the description names the ROM by (`path`, and `path2`
// for a two-chip ROM) hold `rom` now.  A quick checkpoint names the ROM by
// them instead of carrying it, and a restore that finds them gone or changed
// has no ROM: a machine restored from a file that carries its ROM keeps the
// saved machine's paths, which in another browser hold nothing (E4-12).  The
// files are read and compared once per path and ROM, then only checked to be
// unchanged, so an autosave every few seconds does not re-read them.
static bool rom_hint_holds(const char *path, const char *path2, const uint8_t *rom, size_t size) {
    uint64_t crc = codec_crc64(0, rom, size);
    if (s_rom_hint.path && strcmp(s_rom_hint.path, path) == 0 &&
        strcmp(s_rom_hint.path2 ? s_rom_hint.path2 : "", path2) == 0 && s_rom_hint.crc == crc &&
        s_rom_hint.size == size && rom_hint_unchanged(path, &s_rom_hint.st) &&
        (!path2[0] || rom_hint_unchanged(path2, &s_rom_hint.st2)))
        return true;
    // Forget the last answer, then read the files afresh
    free(s_rom_hint.path);
    free(s_rom_hint.path2);
    memset(&s_rom_hint, 0, sizeof s_rom_hint);
    struct stat st = {0}, st2 = {0};
    if (stat(path, &st) != 0 || (path2[0] && stat(path2, &st2) != 0))
        return false;
    size_t n = 0;
    uint8_t *f = path2[0] ? rom_load_lisa_pair(path, path2, &n) : rom_read_file(path, &n, true);
    bool same = f && n == size && memcmp(f, rom, size) == 0;
    free(f);
    if (!same)
        return false;
    // Remember the files that hold it
    s_rom_hint.path = strdup(path);
    s_rom_hint.path2 = path2[0] ? strdup(path2) : NULL;
    if (!s_rom_hint.path || (path2[0] && !s_rom_hint.path2)) {
        free(s_rom_hint.path);
        free(s_rom_hint.path2);
        memset(&s_rom_hint, 0, sizeof s_rom_hint);
        return true; // held, just not remembered
    }
    s_rom_hint.crc = crc;
    s_rom_hint.size = size;
    s_rom_hint.st = st;
    s_rom_hint.st2 = st2;
    return true;
}

// Write the running machine's description, then the files the checkpoint
// carries: each card's ROM, the main ROM -- its bytes as they are in the
// machine's memory, never re-read from the file -- when this kind carries it
// (always in a consolidated checkpoint, in a quick one unless the file it was
// booted from persists and still holds it), and the disks a consolidated
// checkpoint carries.
static void write_description(config_t *cfg, checkpoint_t *cp) {
    // The media up to the moment: a quick save commits each writable disk
    // here, so the description records the commit the checkpoint's disk is at
    media_save_t *ms = media_save_begin(cfg, cp);
    size_t len = 0;
    char *text = ms ? desc_encode(cfg->desc, &len) : NULL;
    if (!text) {
        LOG(0, "Error: cannot describe the machine for the checkpoint");
        media_save_end(ms, NULL);
        checkpoint_set_error(cp);
        return;
    }
    checkpoint_write_description(cp, text, len);
    free(text);
    // Each card's ROM, by its content id: always carried, since a card's ROM
    // is small and the offers it was found among are the host's
    const value_t *slots = desc_get(desc_root(cfg->desc), "slots");
    for (size_t i = 0; slots && slots->kind == VK_LIST && i < slots->list.len; i++) {
        const value_t *seat = &slots->list.items[i];
        const value_t *num = value_map_get(seat, "slot");
        const value_t *cid = value_map_get(seat, "rom_content");
        if (!num || num->kind != VK_INT || !cid || cid->kind != VK_STRING)
            continue;
        bool seen = false; // two cards running one ROM carry it once
        for (size_t k = 0; k < i && !seen; k++) {
            const value_t *other = value_map_get(&slots->list.items[k], "rom_content");
            seen = other && other->kind == VK_STRING && strcmp(other->s, cid->s) == 0;
        }
        const uint8_t *data = NULL;
        size_t size = 0;
        const char *hint = NULL;
        if (!seen && card_slots_rom(cfg, (int)num->i, &data, &size, &hint))
            checkpoint_write_embedded(cp, cid->s, data, size);
    }
    const desc_node_t *root = desc_root(cfg->desc);
    const value_t *rom_desc = desc_get(root, "rom");
    const value_t *rom_id = value_map_get(rom_desc, "id");
    const value_t *p1 = value_map_get(rom_desc, "path");
    const value_t *p2 = value_map_get(rom_desc, "path2");
    const char *path = p1 && p1->kind == VK_STRING ? p1->s : "";
    const char *path2 = p2 && p2->kind == VK_STRING ? p2->s : "";
    const uint8_t *rom = memory_rom_bytes(cfg->memory_map);
    uint32_t rom_size = memory_rom_size(cfg->memory_map);
    // A file that outlives the session (platform_path_persists) and holds
    // the running ROM may be named by a quick checkpoint rather than carried
    bool quick = checkpoint_get_kind(cp) == CHECKPOINT_KIND_QUICK;
    bool hint_persists = platform_path_persists(path) && (!path2[0] || platform_path_persists(path2));
    bool named = quick && rom && hint_persists && rom_hint_holds(path, path2, rom, rom_size);
    if (rom && rom_id && rom_id->kind == VK_STRING && !named)
        checkpoint_write_embedded(cp, rom_id->s, rom, rom_size);
    // The disks a consolidated checkpoint carries as files of its own: each
    // read-only one once, and each ejected one
    media_save_end(ms, cp);
}

// Save current machine state to a checkpoint file.
// STATUS_OK on success; STATUS_E_NOENT with no machine, STATUS_E_IO when the
// file cannot be opened, written or finished.
status_t system_checkpoint(const char *filename, checkpoint_kind_t kind) {
    return checkpoint_save(filename, kind, NULL);
}

// Save the running machine to `filename`; a quick save with `publish_to` is
// renamed over that file once written (system_quick_checkpoint_written hears
// how it ended).
static status_t checkpoint_save(const char *filename, checkpoint_kind_t kind, const char *publish_to) {
    if (!global_emulator) {
        LOG_CLASS_OBJ(checkpoint, NULL, 0, "Error: no emulator instance to checkpoint");
        return STATUS_E_NOENT;
    }
    double start_time = host_time_ms();

    // A large machine's quick save streams to its file: built in memory it
    // needs a second RAM-sized allocation, which the wasm heap may not have
    bool large = memory_ram_size(global_emulator->memory_map) > CHECKPOINT_LARGE_RAM_BYTES;
    checkpoint_t *checkpoint = kind == CHECKPOINT_KIND_QUICK && large ? checkpoint_open_write_streamed(filename)
                                                                      : checkpoint_open_write(filename, kind);
    if (!checkpoint) {
        LOG_CLASS_OBJ(checkpoint, NULL, 0, "Error: failed to open checkpoint file for writing: %s", filename);
        return STATUS_E_IO;
    }
    if (publish_to)
        checkpoint_set_publish(checkpoint, publish_to, system_quick_checkpoint_written);

    // What the machine is, then the block of every object of it that has
    // one, each under its path (checkpoint_blocks.h).
    // Whether it was running is the caller's annotation, not machine state.
    checkpoint_set_was_running(checkpoint,
                               global_emulator->scheduler && scheduler_is_running(global_emulator->scheduler));
    write_description(global_emulator, checkpoint);
    machine_save_blocks(global_emulator, checkpoint);

    if (checkpoint_has_error(checkpoint)) {
        LOG_CLASS_OBJ(checkpoint, NULL, 0, "Error: failed to write checkpoint");
        checkpoint_close(checkpoint);
        return STATUS_E_IO;
    }

    // A consolidated checkpoint is published (renamed into place) here.
    if (!checkpoint_close(checkpoint)) {
        LOG_CLASS_OBJ(checkpoint, NULL, 0, "Error: failed to finish checkpoint %s", filename);
        return STATUS_E_IO;
    }

    double elapsed_ms = host_time_ms() - start_time;
    // Ambient by default — the browser's background auto-saves land here
    // every ~15 s and used to spam the terminal. `log.set class=checkpoint level=2`
    // restores the line; the status bar gets its own push (em_main.c).
    LOG_CLASS_OBJ(checkpoint, NULL, 2, "Checkpoint saved to %s (%.2f ms)", filename, elapsed_ms);
    return STATUS_OK;
}

// The largest card ROM a description may name (a PCI expansion ROM is at most
// 256 KB; a NuBus declaration ROM chip less).
#define SLOT_CARD_ROM_MAX (256u * 1024u)

// A string member of the map `v`, or "".
static const char *map_str(const value_t *v, const char *key) {
    const value_t *x = value_map_get(v, key);
    return x && x->kind == VK_STRING && x->s ? x->s : "";
}

// The resolver of a restore: read a checkpoint's description and resolve
// what it names by content -- the ROM (the bytes the checkpoint carries,
// else the file the machine was booted from, if that still holds the same
// bytes) and each card's ROM (always carried) -- into `res`.  The
// description is checked as a boot checks a document: a model this build
// has, a RAM size and floppy count the model offers, the model's ROM size,
// a well-formed slot table.  Returns the description and *profile, or NULL
// (having said why); res->rom's bytes and the card ROMs are the caller's.
static machine_desc_t *read_description(checkpoint_t *cp, const char *filename, const hw_profile_t **profile,
                                        machine_resources_t *res) {
    *profile = NULL;
    memset(res, 0, sizeof *res);
    size_t len = 0;
    char *raw = checkpoint_read_description(cp, &len);
    char why_desc[160] = "";
    machine_desc_t *d = raw ? desc_decode(raw, len, why_desc, sizeof why_desc) : NULL;
    free(raw);
    if (!d) {
        LOG_CLASS_OBJ(checkpoint, NULL, 0, "Error: checkpoint %s has no machine description this build reads%s%s",
                      filename, why_desc[0] ? ": " : "", why_desc);
        return NULL;
    }
    const desc_node_t *root = desc_root(d);
    const value_t *rom = desc_get(root, "rom");
    const value_t *rsize = value_map_get(rom, "size");
    const char *model = desc_str(root, "model", "");
    uint64_t rom_size = rsize && rsize->kind == VK_INT && rsize->i > 0 ? (uint64_t)rsize->i : 0;
    unsigned long long rom_crc = 0;
    const char *crc_text = map_str(rom, "crc64");
    bool crc_ok = strlen(crc_text) == 16 && sscanf(crc_text, "%16llx", &rom_crc) == 1;
    char cid[ROM_CONTENT_ID_MAX];
    rom_content_id(cid, sizeof cid, rom_size, rom_crc);
    const hw_profile_t *p = machine_find(model);
    int64_t floppies = desc_int(root, "floppies", -1);
    int64_t sense = desc_int(root, "builtin_sense", -1);
    machine_slots_t *slots = malloc(sizeof *slots);
    const char *why = NULL;
    if (!slots)
        why = "out of memory";
    else if (!p)
        why = "it names no model this build has";
    else if (!hw_profile_ram_option_allowed(p, (uint32_t)desc_int(root, "ram_kb", 0)))
        why = "its RAM size is not one the model offers";
    else if (floppies < 0 || floppies > profile_floppy_count(p))
        why = "its floppy drive count is not one the model has";
    else if (sense < 0 || sense > 14 || !crc_ok || strcmp(map_str(rom, "id"), cid) != 0)
        why = "it is corrupt";
    else if (rom_size != p->rom_size)
        why = "its ROM is not the model's ROM size";
    if (why) {
        LOG_CLASS_OBJ(checkpoint, NULL, 0, "Error: checkpoint %s cannot be restored: %s ('%s')", filename, why, model);
        free(slots);
        desc_free(d);
        return NULL;
    }
    // The ROM: carried, or found where the machine was booted from it
    const char *path = map_str(rom, "path"), *path2 = map_str(rom, "path2");
    uint8_t *bytes = malloc((size_t)rom_size);
    bool have = bytes && checkpoint_read_embedded(cp, cid, bytes, (size_t)rom_size);
    if (bytes && !have && !checkpoint_has_error(cp) && path[0]) {
        size_t n = 0;
        uint8_t *f = path2[0] ? rom_load_lisa_pair(path, path2, &n) : rom_read_file(path, &n, true);
        if (f && n == rom_size && codec_crc64(0, f, n) == rom_crc) {
            memcpy(bytes, f, n);
            have = true;
        }
        free(f);
    }
    if (!have) {
        const char *checksum = map_str(rom, "checksum");
        LOG_CLASS_OBJ(
            checkpoint, NULL, 0,
            "Error: checkpoint %s needs the ROM it was saved with (id %s, %llu bytes), which it does not carry "
            "and %s%s no longer holds",
            filename, checksum[0] ? checksum : "unknown", (unsigned long long)rom_size, path[0] ? path : "(no file)",
            path2[0] ? " (with its pair)" : "");
        free(bytes);
        free(slots);
        desc_free(d);
        return NULL;
    }
    // The paths live in the description, which the machine keeps
    res->rom = (rom_image_t){.data = bytes, .size = (size_t)rom_size, .path = path, .path2 = path2[0] ? path2 : NULL};
    // Each card's ROM, which the checkpoint carries by its content
    const value_t *list = desc_get(root, "slots");
    bool ok = list && list->kind == VK_LIST && list->list.len <= MACHINE_SLOTS_MAX;
    for (size_t i = 0; ok && i < list->list.len; i++) {
        const value_t *seat = &list->list.items[i];
        const char *id = map_str(seat, "rom_content");
        if (!id[0])
            continue;
        unsigned long long size = 0, crc = 0;
        ok = sscanf(id, "rom-%llu-%16llx", &size, &crc) == 2 && size && size <= SLOT_CARD_ROM_MAX;
        if (!ok || machine_resources_card(res, id))
            continue;
        uint8_t *card = malloc((size_t)size);
        ok = card && checkpoint_read_embedded(cp, id, card, (size_t)size) && codec_crc64(0, card, (size_t)size) == crc;
        if (ok)
            ok = machine_resources_add_card(res, id, card, (size_t)size, map_str(seat, "rom_hint"));
        else
            free(card);
    }
    // The slot table must read as a bus would build it
    if (!ok || !machine_desc_slots(d, res, slots)) {
        LOG_CLASS_OBJ(checkpoint, NULL, 0,
                      "Error: checkpoint %s cannot be restored: its slot table is corrupt or a card's ROM is missing",
                      filename);
        machine_resources_free_cards(res);
        free(bytes);
        res->rom = (rom_image_t){0};
        free(slots);
        desc_free(d);
        return NULL;
    }
    free(slots);
    *profile = p;
    return d;
}

// The last restored checkpoint's annotation (checkpoint_was_running), for
// the caller of checkpoint.load to decide whether to run the machine.
static bool s_loaded_was_running;

bool system_checkpoint_loaded_was_running(void) {
    return s_loaded_was_running;
}

// Load a saved checkpoint.  `filename` NULL or empty auto-loads the latest
// valid background checkpoint.
int system_checkpoint_load(const char *filename) {
    char auto_buf[1024];
    if (!filename || !*filename) {
        const char *auto_path = find_valid_checkpoint_path();
        if (!auto_path) {
            LOG(0, "No valid checkpoint found");
            return 1;
        }
        snprintf(auto_buf, sizeof(auto_buf), "%s", auto_path);
        LOG(2, "Auto-loading checkpoint: %s", auto_buf);
        filename = auto_buf;
    }

    // 1. Validate, with the running machine untouched: the file's header,
    // build and index (checkpoint_open_read), the description and what it
    // names by content (read_description), the framing of every part, every
    // medium it names (media_probe), and -- from the dry run of the build --
    // a block for every object the description makes, each one its class
    // can read, and every invariant across blocks (machine_validate).  A
    // failure here is the common one -- a file damaged, an image gone or
    // changed -- and changes nothing.
    checkpoint_t *checkpoint = checkpoint_open_read(filename);
    if (!checkpoint) {
        LOG_CLASS_OBJ(checkpoint, NULL, 0, "Error: failed to open checkpoint file for reading: %s", filename);
        return -1;
    }
    const hw_profile_t *profile = NULL;
    machine_resources_t res;
    machine_desc_t *desc = read_description(checkpoint, filename, &profile, &res);
    machine_slots_t *slots = desc ? malloc(sizeof *slots) : NULL;
    bool valid = slots && machine_desc_slots(desc, &res, slots) && checkpoint_validate_records(checkpoint) &&
                 media_probe(checkpoint, desc);
    if (valid) {
        machine_build_params_t params = build_params(profile, desc, &res, slots);
        valid = machine_validate(checkpoint, profile->family, &params, desc);
    }
    free(slots);
    if (!valid) {
        LOG_CLASS_OBJ(checkpoint, NULL, 0, "Error: checkpoint %s cannot be restored; the running machine is untouched",
                      filename);
        free((void *)res.rom.data);
        machine_resources_free_cards(&res);
        desc_free(desc);
        checkpoint_close(checkpoint);
        return -1;
    }

    // 2. Destroy the running machine, then bring each ejected medium to the
    // checkpoint's state (no object holds those), 3. build the saved one.  A
    // failure from here on (the host out of memory, a file gone between the
    // probe and the open) leaves no machine.
    system_replace_begin();
    media_restore_ejected(desc, checkpoint);
    // Ownership of desc is decided before the call: system_create frees it
    // on every failure exit, so it is freed here only when the build never
    // ran.
    bool pre_error = checkpoint_has_error(checkpoint);
    config_t *new_config = pre_error ? NULL : system_create(profile, desc, &res, checkpoint);
    if (pre_error)
        desc_free(desc);
    free((void *)res.rom.data); // copied into the ROM region
    machine_resources_free_cards(&res); // the cards copied theirs
    // A part no constructor read belongs to a machine other than the one
    // built.
    const char *unread = new_config ? checkpoint_unread_part(checkpoint) : NULL;
    if (unread && !checkpoint_has_error(checkpoint)) {
        LOG_CLASS_OBJ(
            checkpoint, NULL, 0,
            "Error: checkpoint does not match the machine: its part '%s' has no place in the %s built from it", unread,
            profile->name);
        checkpoint_set_error(checkpoint);
    }
    if (!new_config || checkpoint_has_error(checkpoint)) {
        LOG(0, "Error: Failed to read checkpoint");
        checkpoint_close(checkpoint);
        system_destroy(new_config);
        system_replace_failed();
        return -1;
    }
    s_loaded_was_running = checkpoint_was_running(checkpoint);
    checkpoint_close(checkpoint);
    LOG_CLASS_OBJ(checkpoint, NULL, 2, "Checkpoint restored from %s", filename);

    // The new machine becomes the active one.  The caller is a typed method
    // on the emulator thread: object nodes and commands are process-wide,
    // not per-config, and nothing between here and the job's entry point
    // keeps a config pointer across this call.
    system_install(new_config, true, platform_pacing());

    // Installing the machine selected the memory map's supervisor view; a CPU saved in
    // user mode re-picks its own only when it next runs, so until then every
    // debugger read (debug.disasm, the memory views) went through the wrong
    // privilege -- on a Lisa, the wrong MMU context, reading $FFFF.
    if (new_config->cpu)
        cpu_select_active_view(new_config->cpu);

    // Force a one-shot screen redraw so the restored framebuffer appears
    platform_force_redraw();

    // Whether the machine was running is not in the checkpoint: the restored
    // machine is stopped, as a built one is, until the caller runs it.
    return 0;
}

// True when a valid background checkpoint exists to load.
bool system_checkpoint_probe(void) {
    return find_valid_checkpoint_path() != NULL;
}

// ===== Typed object-model entry points =====================================
// Thin wrappers the typed methods (floppy.drives[N].insert,
// scsi.attach_hd) call directly — no line
// re-tokenisation, no legacy command framework.

// Insert a floppy image into a drive (or the first free drive when
// drive < 0). Returns 0 on success, negative on error.
int system_fd_insert(const char *path, int drive, int writable) {
    return do_insert_fd(path, drive, writable);
}

// Attach a SCSI hard-disk image at `scsi_id` on `bus` (NULL: refused).
int system_hd_attach_on(struct scsi *bus, const char *path, int scsi_id) {
    return do_attach_hd_on(bus, path, scsi_id);
}

bool system_storage_add_bay(struct config *cfg, const char *bay, unsigned type) {
    if (!cfg || !bay || !*bay || strlen(bay) >= MACHINE_STORAGE_BAY_MAX)
        return false;
    machine_storage_dev_t d = {.type = type};
    snprintf(d.bay, sizeof d.bay, "%s", bay);
    char label[64], position[112];
    machine_bay_label(bay, label, sizeof label, position, sizeof position);
    if (!machine_desc_add_bay(cfg->desc, &d, label))
        return false;
    // The bay is an object: its entry names its class
    struct object *o = path_object(bay);
    const class_desc_t *cls = o ? object_class(o) : NULL;
    if (cls && cls->name)
        desc_set_class(desc_find(cfg->desc, bay), cls->name);
    return true;
}
