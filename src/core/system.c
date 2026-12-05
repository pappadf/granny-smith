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
#include "checkpoint.h"
#include "checkpoint_images.h"
#include "checkpoint_machine.h"
#include "codec.h"
#include "cpu.h"
#include "display.h"
#include "drive_catalog.h"
#include "floppy.h"
#include "gs_assert.h"
#include "host_input.h"
#include "image.h"
#include "image_kind.h"
#include "image_wrap.h"
#include "keyboard.h"
#include "log.h"
#include "machine_parts.h"
#include "machine_profile.h"
#include "media_ejected.h"
#include "memory.h"
#include "mouse.h"
#include "nubus.h"
#include "out.h"
#include "pci.h"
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
#include "via.h"
#include "vrom.h"
#include "event/event.h"
#include "record/record.h"

#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

LOG_USE_CATEGORY_NAME("system");

static void machine_nodes_destroy(config_t *cfg);

// The active machine (NULL before the first boot), private to this file:
// everyone else reads it through system_config() / system_running().
// Ownership contract: system.c is the only writer -- system_install publishes
// a fully built config and system_destroy clears the pointer when it destroys
// the config it names -- and every reader is expected to run on the emulator
// thread, so no barrier is needed today (nothing enforces this; a reader on
// another thread needs a real publication protocol first).  A constructor
// never reads it (it uses the cfg it was given; the system_*() accessors
// assert this).
static config_t *global_emulator = NULL;

// The most disk images one machine tracks; also the bound a restored
// checkpoint's image list is checked against (config_max_images).
#define MAX_IMAGES 10

// A machine's tracked disk images (config_t.image_table): system.c owns them
// and closes them at teardown, or when a drive gives one up (an ejected
// floppy, config_release_image); everyone else goes through the accessors.
// Slots run from 0 to view.n - 1; a released slot is NULL until an addition
// reuses it.
struct image_table {
    image_t *items[MAX_IMAGES];
    image_list_t view; // {items, n}: the list config_images hands out
};

// A new, empty image table, or NULL when out of memory.
static struct image_table *image_table_new(void) {
    struct image_table *t = calloc(1, sizeof(*t));
    if (t)
        t->view.items = t->items;
    return t;
}

// Close every tracked image and free the table.
static void image_table_free(config_t *cfg) {
    struct image_table *t = cfg->image_table;
    if (!t)
        return;
    for (int i = 0; i < t->view.n; ++i)
        if (t->items[i])
            image_close(t->items[i]);
    free(t);
    cfg->image_table = NULL;
}

// Config field accessors for opaque handle access
image_t *config_get_image(const config_t *cfg, int index) {
    if (!cfg || !cfg->image_table || index < 0 || index >= cfg->image_table->view.n)
        return NULL;
    return cfg->image_table->items[index];
}
int config_get_n_images(const config_t *cfg) {
    return cfg && cfg->image_table ? cfg->image_table->view.n : 0;
}
int config_max_images(void) {
    return MAX_IMAGES;
}
const image_list_t *config_images(config_t *cfg) {
    return cfg && cfg->image_table ? &cfg->image_table->view : NULL;
}

// Add an image to the config's tracked image list.  Runtime-checked
// rather than asserted because asserts compile out under release builds
// and silent overflow past the table would be a memory-corruption bug.
void config_add_image(config_t *cfg, image_t *image) {
    if (!cfg || !cfg->image_table || !image)
        return;
    struct image_table *t = cfg->image_table;
    // A slot an eject released first: a floppy swapped in and out of an
    // install would otherwise use up the table.
    for (int i = 0; i < t->view.n; ++i) {
        if (!t->items[i]) {
            t->items[i] = image;
            return;
        }
    }
    if (t->view.n >= MAX_IMAGES) {
        LOG(1, "config_add_image: image table full (max %d), dropping image", MAX_IMAGES);
        return;
    }
    t->items[t->view.n++] = image;
}

// Close a tracked image its drive gave up (an ejected disk) and free its
// slot, so the file is released at once: it can then be copied, renamed,
// deleted or replaced.  A writable disk with writes in its delta is closed
// cleanly and listed as ejected, so inserting the same file again continues
// where it left off (media_ejected.h).  An image the table does not hold is
// left to whoever owns it.
void config_release_image(config_t *cfg, image_t *image) {
    struct image_table *t = (cfg && image) ? cfg->image_table : NULL;
    if (!t)
        return;
    for (int i = 0; i < t->view.n; ++i) {
        if (t->items[i] == image) {
            t->items[i] = NULL;
            ejected_release(cfg, image);
            return;
        }
    }
}

// Set while system_create builds a machine.  The machine under construction
// is not the active machine -- it may be built while another one runs -- so a
// constructor reaches its devices through the cfg it was given, never through
// the accessors below, which name the ACTIVE machine.  They assert it.
static bool s_constructing;
// The machine system_create is building (NULL between builds): what a
// class's construct reaches the machine's infrastructure through.
static config_t *s_building;

config_t *system_building(void) {
    GS_ASSERTF(s_building, "system_building() outside a build");
    return s_building;
}
#define NOT_DURING_CONSTRUCTION()                                                                                      \
    do {                                                                                                               \
        if (s_constructing)                                                                                            \
            construction_misuse(__func__);                                                                             \
    } while (0)

// The assert handler itself reads the active machine (its backtrace), so the
// flag is cleared before it runs.
static void construction_misuse(const char *accessor) {
    (void)accessor; // unused when asserts compile out
    s_constructing = false;
    event_hold(0);
    GS_ASSERTF(false, "%s() names the active machine; a constructor uses its own cfg", accessor);
}

// The running machine's input devices, found by role: its ADB bus, else the
// quadrature mouse and the M0110 keyboard of a compact PAL board.  None on a
// Lisa (its COPS takes host input through the substrate).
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
// ALONE.  That was survivable on PDM and TNT only because their substrate
// handlers happened to call ppc_reset() from inside the bus half.  On the AV
// families nothing reset the 68040 at all, so a guest Cuda CMD_RESET -- which
// is how System 7.5 restarts an AV machine -- re-armed the ROM overlay and
// left the CPU executing from wherever it was: RAM yanked out from under
// $00000000 with the machine still running.
//
// One entry point now does both halves, in the order the hardware imposes:
// the overlay must be back before the vectors at $0/$4 are read.
// The CPU to its reset vector: the 68k cores fetch SSP and PC from the ROM,
// the PowerPC goes to its reset state.  The CPU half of every reset level,
// and the one CPU reset a new machine gets at construction.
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
// So this is level 2 with the RAM image cleared to the state a freshly
// constructed machine has (memory_map_init calloc's it) -- deterministic,
// where real DRAM would come up indeterminate.  The clear is what makes the
// ROM's warm-start check take the cold path.  It runs BEFORE the reset so
// the vector fetch reads a cold machine.
void system_machine_power_cycle(void) {
    config_t *cfg = global_emulator;
    if (!cfg || !cfg->memory_map)
        return;
    // power_on over the machine's tree: each class's own (DRAM loses its
    // contents, the ADB devices lose power, ...)
    object_power_on_tree(machine_object());
    // State a power-up initialises and /RESET does not (machine_profile.h).
    if (cfg->machine && cfg->machine->substrate->power_on)
        cfg->machine->substrate->power_on(cfg);
    // NuBus cards lose their VRAM as main RAM does (a board's built-in video
    // is its substrate's power_on).
    if (cfg->nubus)
        nubus_power_on(cfg->nubus);
    if (cfg->pci)
        pci_power_on(cfg->pci); // and PCI display devices theirs
    system_machine_reset();
}

// The 68k RESET instruction asserts the bus /RESET line, which resets the
// external peripheral chips (SCSI, NuBus cards, …) to their power-on state.
// It does NOT reset the CPU core (registers / caches / MMU) — that is why the
// boot ROM reconfigures the MMU itself (PMOVE) right after executing RESET.
// A Mac warm restart (Finder ▸ Restart) runs exactly this: mask interrupts →
// RESET → set up the MMU → jump to the boot entry.  Without this, the SCSI
// controller and the video card would carry stale OS-session state into the
// reboot (a garbage-video hang + a write_mr phase assertion).
// The devices every Macintosh board wires to /RESET, whatever its chipset.
// A family's bus_reset calls this and then adds its own.
//
// This used to BE system_reset_devices() -- a core-owned list of two devices
// that no board could extend, which is why it never grew a PCI arm and why
// adding one there would have been dead code.
void system_reset_common_devices(config_t *cfg) {
    if (!cfg)
        return;
    // Each object on the net, by its class's reset: the SCSI buses (a reset
    // condition on the wire frees the bus and returns every target to its
    // power-on state; a 5380's registers clear too), both VIAs (VIA1's
    // Overlay output goes high, which is why the ROM overlay comes back), the
    // RTC (its /CE floats once VIA1 lets go of PB2), the SCC and the floppy
    // chip ("MC68000, VIA, SWIM, SCC, SCSI, BBU")
    object_reset_tree(machine_object());
    if (cfg->nubus)
        nubus_reset(cfg->nubus); // each populated card → power-on state
    if (cfg->pci)
        pci_reset(cfg->pci); // PCI RST#, on the same net
}

// Level 1 -- the 68k RESET opcode asserts the peripheral reset line.
//
// It now delegates to the board's own /RESET destination list instead of
// resetting a fixed pair of devices.  Two consequences, both intended and
// both per the sources in machine_profile.h: a guest RESET re-arms the ROM
// overlay (it did not before, and the boot ROM executes RESET while the
// overlay is already on), and the PPC families' chipsets are reached for the
// first time from this path.  Weak so the single-step CPU suite, which
// executes the RESET opcode without system.c, links its stub instead.
__attribute__((weak)) void system_reset_devices(void) {
    config_t *cfg = global_emulator;
    if (!cfg || !cfg->machine || !cfg->machine->substrate->bus_reset) {
        // No bus_reset bound (the Lisa -- a gap, not hardware).  Fall back
        // to the common set so it keeps the behaviour it had.
        system_reset_common_devices(cfg);
        return;
    }
    cfg->machine->substrate->bus_reset(cfg);
}

// One accessor for the active machine's subsystem `field`: NULL with no
// machine, an assert during construction.  Adding a subsystem accessor is
// this one line plus its declaration in system.h.
#define DEFINE_SUBSYSTEM_ACCESSOR(type, name, field)                                                                   \
    type *name(void) {                                                                                                 \
        NOT_DURING_CONSTRUCTION();                                                                                     \
        return global_emulator ? global_emulator->field : NULL;                                                        \
    }

DEFINE_SUBSYSTEM_ACCESSOR(scheduler_t, system_scheduler, scheduler) // the scheduler
DEFINE_SUBSYSTEM_ACCESSOR(memory_map_t, system_memory, memory_map) // the memory map
DEFINE_SUBSYSTEM_ACCESSOR(debug_t, system_debug, debugger) // the debugger
DEFINE_SUBSYSTEM_ACCESSOR(cpu_t, system_cpu, cpu) // the 68K main CPU (NULL on PowerPC)
DEFINE_SUBSYSTEM_ACCESSOR(rtc_t, system_rtc, rtc) // the RTC / PRAM chip

// Main-CPU debug interface accessor.  Returns NULL until
// a machine with a main CPU has been built (ctx doubles as the "populated"
// flag — system_create fills the vtable right after substrate init).
const struct cpu_debug_if *system_cpu_debug_if(void) {
    NOT_DURING_CONSTRUCTION();
    if (!global_emulator || !global_emulator->cpu_dbg.ctx)
        return NULL;
    return &global_emulator->cpu_dbg;
}

// The active machine configuration (what host-input/object methods act on).
config_t *system_config(void) {
    NOT_DURING_CONSTRUCTION();
    return global_emulator;
}

config_t *system_running(void) {
    return global_emulator;
}

struct scheduler *system_running_scheduler(void) {
    return global_emulator ? global_emulator->scheduler : NULL;
}

// Per-kind sums of the tracked images' I/O counters -- the images the
// machine's drives were given; host-side browsing opens its own handles and
// never counts.  An ejected image does no I/O, so it never lights.
void system_drive_io_counts(uint64_t reads[DRIVE_KIND_COUNT], uint64_t writes[DRIVE_KIND_COUNT]) {
    for (int k = 0; k < DRIVE_KIND_COUNT; k++)
        reads[k] = writes[k] = 0;
    config_t *cfg = global_emulator;
    for (int i = 0; i < config_get_n_images(cfg); i++) {
        const image_t *img = config_get_image(cfg, i);
        if (!img)
            continue;
        image_kind_t kind = image_get_kind(img);
        int k = kind == IMAGE_KIND_FLOPPY ? DRIVE_KIND_FD : kind == IMAGE_KIND_CD ? DRIVE_KIND_CD : DRIVE_KIND_HD;
        reads[k] += image_get_reads(img);
        writes[k] += image_get_writes(img);
    }
}

// Host-input dispatch through the machine substrate.  Every
// substrate implements these — Macs route to the shared mac_input_* helpers
// (keyboard / Toolbox cursor), the Lisa to its COPS — so there is one uniform
// path and no caller-side fallback.  Each returns 0 on success, <0 on failure
// (unknown key/mode, uninitialised memory, no machine).
int system_input_key(int adb_code, bool down) {
    config_t *cfg = global_emulator;
    if (!cfg || !cfg->machine || !cfg->machine->substrate->input_key)
        return -1;
    if (adb_code < 0 || adb_code > 0x7F)
        return -1;
    return cfg->machine->substrate->input_key(cfg, adb_code, down);
}
int system_input_key_raw(uint8_t byte) {
    config_t *cfg = global_emulator;
    if (!cfg || !cfg->machine || !cfg->machine->substrate->input_key_raw)
        return -1;
    return cfg->machine->substrate->input_key_raw(cfg, byte);
}
int system_input_mouse_move(int x, int y, const char *mode) {
    config_t *cfg = global_emulator;
    if (!cfg || !cfg->machine || !cfg->machine->substrate->input_mouse_move)
        return -1;
    return cfg->machine->substrate->input_mouse_move(cfg, x, y, mode);
}
int system_input_mouse_button(bool down, const char *mode) {
    config_t *cfg = global_emulator;
    if (!cfg || !cfg->machine || !cfg->machine->substrate->input_mouse_button)
        return -1;
    return cfg->machine->substrate->input_mouse_button(cfg, down, mode);
}

// System-level framebuffer accessor: thin wrapper over system_display()
// for renderer call sites that want just the raw bits pointer.
uint8_t *system_framebuffer(void) {
    display_t *d = system_display();
    return d ? (uint8_t *)d->bits : NULL;
}

display_t *system_display_synced(void) {
    display_t *d = system_display();
    display_sync_pixels(d);
    return d;
}

// System-level display accessor: the display device the monitor is plugged
// into.  A card (or a built-in video that is a slot device -- the SE/30's,
// the IIci's RBV, the TNT's Control, Gossamer's Rage Pro) marked connected
// by the configuration wins; otherwise the machine's own built-in video
// (substrate .display -- Plus, Lisa, the DAFB, CIVIC, Ariel).  Returns NULL
// when no machine is booted or the booted machine has no screen (a IIcx with
// no card seated, or a configuration that plugs no monitor in).
display_t *system_display(void) {
    NOT_DURING_CONSTRUCTION();
    config_t *cfg = global_emulator;
    if (!cfg || !cfg->machine)
        return NULL;
    display_t *connected = cfg->nubus ? nubus_connected_display(cfg->nubus) : NULL;
    if (!connected && cfg->pci)
        connected = pci_connected_display(cfg->pci);
    if (connected)
        return connected;
    return cfg->machine->substrate->display ? cfg->machine->substrate->display(cfg) : NULL;
}

// Check if emulator is initialized and running
bool system_is_initialized(void) {
    return global_emulator != NULL;
}

// Whether the current machine's main CPU is a PowerPC (false with none)
bool system_cpu_is_ppc(void) {
    return global_emulator && global_emulator->cpu_arch == CPU_ARCH_PPC;
}

// Return the id of the current machine, or NULL if none is active
const char *system_machine_model_id(void) {
    if (!global_emulator || !global_emulator->machine)
        return NULL;
    return global_emulator->machine->id;
}

// Floppy insertion through the machine substrate: every
// substrate implements fd_present/fd_insert — Macs route to mac_fd_* (their
// IWM/SWIM via cfg->floppy), the Lisa to its parallel FDC — so there is one
// uniform path and no cfg->floppy special-case here.
//
// A substrate without the hooks (none today) has no drive a disk can go in,
// and both helpers say so the same way: sys_fd_is_inserted answers
// "occupied" so no drive is ever picked for it, and sys_fd_insert refuses.
// Callers pick before they insert (sys_fd_pick), so the refusal is the
// backstop, never the first answer.
static bool sys_fd_is_inserted(config_t *cfg, int drive) {
    if (cfg->machine && cfg->machine->substrate->fd_present)
        return cfg->machine->substrate->fd_present(cfg, drive);
    return true; // no controller: nothing can be inserted, so never pickable
}

static int sys_fd_insert(config_t *cfg, int drive, image_t *disk) {
    if (cfg->machine && cfg->machine->substrate->fd_insert)
        return cfg->machine->substrate->fd_insert(cfg, drive, disk);
    return -1;
}

// Public present-state accessor for the active machine's floppy drive `drive`.
bool system_fd_present(int drive) {
    return global_emulator ? sys_fd_is_inserted(global_emulator, drive) : false;
}

// ============================================================================
// Static helpers for inlined command logic (shared by unified handlers)
// ============================================================================

// Insert a floppy disk image into the first free (or preferred) drive.
// writable: 1=writable, 0=read-only, -1=default (writable).
// preferred: drive number (0 or 1), or -1 for auto-select.
// The machine's floppy drives: the drives its controller was built with (a
// position the configuration left empty has none), never more than the
// controller's two.  Drive selection is bounded by this, not by
// FLOPPY_NUM_DRIVES -- a one-drive Mac has no drive 1 to pick.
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

// The running machine's SCSI bus by storage id (see the header).
scsi_t *system_scsi_bus(const char *id) {
    scsi_t *bus;
    for (int n = 0; id && (bus = machine_find_role("scsi_bus", n)) != NULL; n++)
        if (strcmp(scsi_bus_id(bus), id) == 0)
            return bus;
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
    image_t *disk = image_open_kind(
        path, &(image_open_opts_t){.kind = IMAGE_KIND_FLOPPY, .writable = writable, .honour_media_lock = honour_lock},
        err, sizeof err);
    if (!disk) {
        out_printf("fd insert: %s\n", err);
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
    config_add_image(config, disk);
    // The drive by its object path, 0-based like the path: the page's own
    // messages number drives from 1, and a bare "drive 0" read as another one.
    out_printf("fd insert: inserted %s into machine.floppy.drive[%d].\n", path, target);
    return 0;
}

// Attach a SCSI hard disk image. Delegates to system_attach_scsi_hd().
// Returns 0 on success, -1 on error.
static int do_attach_hd_on(struct scsi *bus, const char *path, int scsi_id) {
    if (scsi_id < 0 || scsi_id > 7) {
        out_printf("hd attach: invalid SCSI ID %d (expected 0..7)\n", scsi_id);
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
    return system_attach_scsi_hd(config, bus ? bus : system_scsi_bus("scsi"), path, scsi_id) ? 0 : -1;
}

static int do_attach_hd(const char *path, int scsi_id) {
    return do_attach_hd_on(NULL, path, scsi_id);
}

// One-time, machine-independent process setup: log categories, the image
// system, the AppleTalk network.
void system_init(void) {
    out_printf("Granny Smith build %s\n", build_id_get());

    // Built-in machine profiles are a static const array in machine.c
    // (machine_find / machine_list walk it) — no runtime registration needed.

    // Create every category the manifest declares, so `log.levels` lists the
    // complete set rather than only what has already been
    // hit or configured.  This replaces a one-off registration of
    // "appletalk" that existed for exactly this reason -- and whose presence
    // was the tell that a manifest was missing.
    log_register_manifest();

    // An insert of a disk the running machine ejected with writes continues
    // its delta (media_ejected.h).
    ejected_install_lookup();

    // The AppleTalk network: host state, one per process.  Machines plug into
    // it as they are built (atalk_conn_new) and never tear it down.
    appletalk_network_init();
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
        LOG(0, "warning: default share: cannot create %s: %s", path, strerror(errno));
        return;
    }
    char err[192];
    if (atalk_afp_volume_add(GS_DEFAULT_SHARE_NAME, path, err, sizeof(err)) < 0)
        LOG(0, "warning: default share: %s", err);
}

// The quick-checkpoint heartbeat: the web status bar flashes on it.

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

static double g_last_quick_checkpoint_ms = 0.0;
static bool g_quick_verbose = false;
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
    // (the rate limit already says "not yet") and count.
    if (checkpoint_quick_in_flight()) {
        checkpoint_quick_note_skipped();
        return STATUS_OK;
    }

    // Serialise here (the guest state is this thread's); the write and the
    // rename over final_path run on the I/O worker, which reports through
    // system_quick_checkpoint_written -- or, without a worker, inline and
    // before system_checkpoint returns.
    g_quick_verbose = verbose;
    snprintf(g_quick_final_path, sizeof g_quick_final_path, "%s", final_path);
    checkpoint_publish_next(final_path);
    rc = system_checkpoint(tmp_path, CHECKPOINT_KIND_QUICK);
    if (rc != STATUS_OK) {
        LOG_ALERT("checkpoint (%s) failed: %s (status %d, %s)", reason ? reason : "background",
                  quick_checkpoint_status_text(rc), rc, tmp_path);
        checkpoint_publish_next(NULL);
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

void system_quick_checkpoint_written(bool ok, double ms, const char *error) {
    if (ok) {
        event_emitf(GS_EVENT_NOTIFY, "{\"event\":\"checkpoint_saved\",\"elapsed_ms\":%.2f}", ms);
        if (g_quick_verbose)
            out_printf("Checkpoint saved to %s (%.2f ms)\n", g_quick_final_path, ms);
    } else {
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
    status_t rc = system_quick_checkpoint(reason ? reason : "manual", true, false);
    checkpoint_quick_wait();
    return rc == STATUS_OK ? 0 : -1;
}

// Clear checkpoint files inside the current machine directory: drops
// True when `path` is the delta or journal of an image the machine holds
// open: clearing must not pull a live file from under it.
static bool image_file_in_use(const char *path) {
    config_t *cfg = global_emulator;
    for (int i = 0; i < config_get_n_images(cfg); i++) {
        const image_t *img = config_get_image(cfg, i);
        if (!img)
            continue;
        if ((image_get_delta_path(img) && strcmp(image_get_delta_path(img), path) == 0) ||
            (image_get_journal_path(img) && strcmp(image_get_journal_path(img), path) == 0))
            return true;
    }
    return false;
}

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

// The storage devices a machine is built with: the document's (a restore's
// description is one), else the model's default configuration.
static void storage_configure(config_t *cfg) {
    if (cfg->build_opts.storage_given) {
        cfg->n_storage = cfg->build_opts.n_storage;
        memcpy(cfg->storage, cfg->build_opts.storage, sizeof cfg->storage);
    } else {
        for (const storage_device_decl_t *s = cfg->machine->default_storage;
             s && s->bus && cfg->n_storage < MACHINE_STORAGE_MAX; s++) {
            machine_storage_dev_t *d = &cfg->storage[cfg->n_storage++];
            snprintf(d->bus, sizeof d->bus, "%s", s->bus);
            d->unit = s->unit;
            d->type = s->type;
        }
    }
}

// What the machine under construction is, from the build options as the
// build resolved them: kept in cfg->description once build_opts is cleared.
static void describe_construction(config_t *cfg) {
    machine_description_t *d = &cfg->description;
    const machine_build_opts_t *o = &cfg->build_opts;
    memset(d, 0, sizeof *d); // the padding too: the description is written whole
    snprintf(d->model, sizeof d->model, "%s", cfg->machine->id);
    d->ram_kb = cfg->ram_size / 1024u; // exact: ram_size = ram_kb * 1024
    d->n_floppies = machine_floppy_count(cfg);
    snprintf(d->rom_path, sizeof d->rom_path, "%s", o->rom.path ? o->rom.path : "");
    snprintf(d->rom_path2, sizeof d->rom_path2, "%s", o->rom.path2 ? o->rom.path2 : "");
    d->n_options = o->n_options;
    memcpy(d->options, o->options, sizeof d->options);
    d->builtin_sense = o->builtin_sense;
    d->builtin_connected = o->builtin_connected ? 1 : 0;
    snprintf(d->builtin_monitor, sizeof d->builtin_monitor, "%s", o->builtin_monitor);
}

// Put the running machine's memory map back after a build selected its own:
// the aliases memory_map_select derives, plus the access pair the CPU had
// chosen, which selection resets to supervisor (a 68000 re-picks it only on a
// mode change).
static void reselect_active_map(uintptr_t *active_read, uintptr_t *active_write) {
    memory_map_select(global_emulator ? global_emulator->memory_map : NULL);
    if (global_emulator) {
        g_active_read = active_read;
        g_active_write = active_write;
    }
}

// The bracket around every substrate teardown: stop the scheduler so no
// device callback fires mid-teardown, let the family delete what its
// construct made beside the engine, then the engine destroys what it built
// (the family's private state with it).  Tolerates a partially-constructed
// machine.
static void machine_teardown_bracket(config_t *cfg) {
    if (cfg->scheduler)
        scheduler_stop(cfg->scheduler);
    if (cfg->machine && cfg->machine->substrate->teardown)
        cfg->machine->substrate->teardown(cfg);
    // What the build engine made, after the family's own teardown; the
    // family's state is the engine's then (its objects' destroy frees it)
    if (cfg->machine)
        machine_build_destroy(cfg, cfg->machine->substrate->build);
    cfg->machine_context = NULL;
}

// Create an emulator instance for the given machine profile: allocate the
// config_t, wire the machine descriptor, and build it (machine_build).
config_t *system_create(const hw_profile_t *profile, const machine_build_opts_t *opts, checkpoint_t *checkpoint) {

    assert(profile != NULL);
    assert(profile->substrate != NULL && profile->substrate->build != NULL);
    assert(opts != NULL && opts->ram_kb != 0);
    assert(checkpoint != NULL || (opts->rom.data != NULL && opts->rom.size != 0)); // a machine has its ROM

    config_t *cfg = malloc(sizeof(config_t));
    if (!cfg)
        return NULL;
    memset(cfg, 0, sizeof(config_t));
    cfg->image_table = image_table_new();
    if (!cfg->image_table) {
        free(cfg);
        return NULL;
    }
    cfg->build_opts = *opts;

    // The build selects its own memory map (memory_map_init); afterwards the
    // running machine's goes back exactly as it was, down to the access mode
    // its CPU had the fast path in.
    uintptr_t *const active_read = g_active_read, *const active_write = g_active_write;

    cfg->machine = profile;
    // Main-CPU architecture tag: derived from the
    // profile's cpu_model; the substrate init below builds the matching core.
    cfg->cpu_arch = cpu_arch_for_model(profile->cpu_model);

    // The RAM size is a build option: the caller validated and defaulted it.
    cfg->ram_size = cfg->build_opts.ram_kb * 1024u;

    // What the machine is -- the model, the RAM, the storage -- comes from
    // the build options on a restore as on a boot: the restore read them
    // from the checkpoint's description (system_checkpoint_load).
    storage_configure(cfg);

    // Build the machine (machine_build.h): the family's objects and its own
    // construct register their object nodes against cfg; the object-model
    // root that wraps them is installed later, by system_install
    // (root_install), so the build never touches the root.  A non-zero return
    // means the machine could not be built (an allocation failure, a resource
    // gone); tear down whatever was made and report the failure rather than
    // handing back a half-built config.  Every teardown tolerates a
    // partially-constructed machine, which is what makes this safe here.
    s_constructing = true;
    s_building = cfg;
    event_hold(1);
    int built = machine_build(cfg, checkpoint, profile->substrate->build,
                              &(machine_build_params_t){.profile = profile, .opts = &cfg->build_opts});
    if (built != 0) {
        s_constructing = false;
        s_building = NULL;
        event_hold(0);
        LOG(0, "Error: failed to construct %s", profile->name);
        machine_teardown_bracket(cfg);
        image_table_free(cfg);
        ejected_free(cfg);
        object_destroy(&cfg->irq_router_object);
        machine_nodes_destroy(cfg);
        machine_parts_free(cfg);
        free(cfg);
        reselect_active_map(active_read, active_write);
        return NULL;
    }

    // The seeding step: a NEW machine's parameter memory gets the records that
    // follow from its configuration -- the startup device, AppleTalk -- after
    // every device and its factory content exist and before the first
    // instruction.  Never on a restore: the store came back from the
    // checkpoint, and whatever the guest chose since is state.
    if (!checkpoint && profile->substrate->seed)
        profile->substrate->seed(cfg);

    // The build options are construction's arguments, and construction is
    // over: every device took what it needed (the memory map copied the ROM,
    // the buses their slot entries, the video its monitor strap).  Nothing
    // reads them again; the machine keeps only its description of them.
    describe_construction(cfg);
    cfg->build_opts = machine_build_opts_default();

    // A new machine powers on: the CPU starts from its reset vector, with the
    // ROM already in place, by the same path every reset takes.  Every device
    // was constructed in its power-on state, so the board's /RESET net has
    // nothing to do.  A restored CPU carries its own state.
    if (!checkpoint)
        system_cpu_reset(cfg);

    // Bind the main-CPU debug seam to whichever core the substrate built.
    switch (cfg->cpu_arch) {
    case CPU_ARCH_M68K:
        if (cfg->cpu)
            cfg->cpu_dbg = cpu_debug_if(cfg->cpu);
        break;
    case CPU_ARCH_PPC:
        if (cfg->ppc)
            cfg->cpu_dbg = ppc_debug_if(cfg->ppc);
        break;
    }

    // The `machine.adb.keyboard` object, per machine.  After the substrate
    // because it wants the scheduler.
    cfg->host_input = host_input_init(cfg, cfg->scheduler);

    // A restore: the machine is built; load every part over it.  The event
    // queue is the scheduler's block, so nothing that loads may post or cancel
    // an event (it would land in, or be lost from, the queue the scheduler
    // loads).
    if (checkpoint) {
        cfg->restore_media = opts->media;
        scheduler_freeze_queue(cfg->scheduler, true);
        machine_parts_load(cfg, checkpoint);
        scheduler_freeze_queue(cfg->scheduler, false);
        cfg->restore_media = NULL;
    }
    s_constructing = false;
    s_building = NULL;
    event_hold(0);

    // The fast-path aliases go back to the active machine's (none: a boot or
    // a load destroyed it first) until the install step.
    reselect_active_map(active_read, active_write);

    return cfg;
}

// Set while a replace destroys the running machine (system_replace_begin):
// what outlives a replace -- a recording -- is kept through the destroy.
// The nodes a family made through machine_board_node and machine_chip_node,
// children before the board.
static void machine_nodes_destroy(config_t *cfg) {
    for (int i = (int)(sizeof cfg->node_owned / sizeof cfg->node_owned[0]) - 1; i >= 0; i--)
        object_destroy(&cfg->node_owned[i]);
    object_destroy(&cfg->board_object);
}

static bool s_replacing;

// One machine at a time: a boot or a load that has validated everything it
// can without a machine announces the replace, then destroys the running
// machine before it builds the new one.  Nothing is built beside a running
// machine, so nothing it holds -- its disks' deltas, its AppleTalk names --
// can be touched by a build that then fails.
void system_replace_begin(void) {
    config_t *old = global_emulator;
    if (!old)
        return;
    event_emitf(GS_EVENT_STATE, "{\"event\":\"machine_replacing\"}");
    // A run in progress ends first, so its mode_ended event goes out while
    // the machine still exists; a background checkpoint's write in flight
    // lands before the machine goes.
    if (old->scheduler)
        scheduler_stop(old->scheduler);
    checkpoint_quick_wait();
    s_replacing = true;
    system_destroy(old);
    s_replacing = false;
    GS_ASSERT(global_emulator == NULL);
    memory_map_select(NULL);
    machine_set_active_label(NULL);
    adb_bus_describe(NULL, NULL);
}

// A replace whose build failed after the running machine was destroyed:
// there is no machine, as after a shut-down, and the services that kept
// their state across the replace release it.
void system_replace_failed(void) {
    recorder_machine_gone();
    LOG(0, "No machine: the replacement could not be built");
    event_emitf(GS_EVENT_STATE, "{\"event\":\"machine_shut_down\"}");
}

// Make a constructed machine the active one.  Everything that names "the
// active machine" changes here and nowhere else.
void system_install(config_t *cfg, bool restored, const struct host_pacing *pacing) {
    GS_ASSERT(global_emulator == NULL);
    global_emulator = cfg;
    memory_map_select(cfg->memory_map);

    // Label the machine container node with the active model name so the
    // SYSTEM tab shows "Macintosh IIcx" rather than the bare "machine"
    // segment.
    machine_set_active_label(cfg->machine->name);
    // The keyboard-and-mouse node says what this machine has: ADB only where
    // there is an ADB bus, else the substrate's own name for it (the Lisa's
    // COPS) or the neutral default (a Plus).
    const machine_substrate_t *substrate = cfg->machine->substrate;
    if (machine_find_role_node("adb", 0))
        adb_bus_describe("ADB", "Apple Desktop Bus: keyboard and mouse");
    else
        adb_bus_describe(substrate ? substrate->input_label : NULL, substrate ? substrate->input_doc : NULL);

    // The expansion buses' slot trees (machine.nubus.slot[N], machine.pci.
    // slot[N]) -- and with them machine.screen.source -- project this
    // machine's cards.  They are process state, so they change here, never
    // while a machine is being built.  Before root_install, which attaches the
    // bus nodes they register.
    if (cfg->nubus)
        nubus_objects_build(cfg->nubus);
    if (cfg->pci)
        pci_objects_build(cfg->pci);

    // Stand up the object-model root: attaches stub classes for
    // cpu/memory/scheduler/machine/shell/storage so `eval` can read
    // runtime state.
    root_install(cfg);

    // The debugger's node and the memory-logpoint hook it owns.
    debug_activate(cfg->debugger);

    // The new machine takes the AppleTalk cable.  The one it replaced came
    // off it when it was destroyed, its sessions closing as a server sees a
    // Mac vanish; the network itself is untouched.
    atalk_conn_plug(machine_find_role("appletalk", 0));

    // Cold boot: stamp out a manifest documenting what was set up.  Skipped
    // on checkpoint restore — the manifest is fixed at original creation
    // time and is purely informational.  Failure is non-fatal.
    if (!restored && checkpoint_machine_dir())
        checkpoint_machine_write_manifest(cfg);

    // A new machine is active: machine.boot and checkpoint.load both end here
    // (machine.restart builds nothing).  The page reloads its object trees on this.
    // The machine runs as the host says from its first frame: a machine is
    // built at the default pacing and given the host's here.
    scheduler_apply_pacing(cfg->scheduler, pacing);
    scheduler_announce_speed(cfg->scheduler);
    event_emitf(GS_EVENT_STATE, "{\"event\":\"machine_booted\",\"model\":\"%s\",\"restored\":%s}",
                cfg->machine->id ? cfg->machine->id : "", restored ? "true" : "false");
    platform_machine_attached();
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

    // Destroyed while still the active machine, as a headless quit does;
    // system_destroy clears the active-machine pointer.  Teardown unplugs it
    // from the AppleTalk cable and drops its object tree (root_uninstall_if,
    // debug_cleanup, the expansion buses' slot trees).
    system_destroy(old);
    GS_ASSERT(global_emulator == NULL);
    memory_map_select(NULL);
    // The machine container shows the bare "machine" segment again.
    machine_set_active_label(NULL);
    adb_bus_describe(NULL, NULL); // and the input node names no machine's wire

    LOG(1, "Machine shut down");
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

    // Tear down the object-model root before machine teardown so stub
    // getters cannot dereference half-freed subsystem state.  Use the
    // _if variant so the destroy of an already-replaced config (e.g.,
    // after `checkpoint --load` ran system_create(new) before us) does
    // NOT wipe the just-installed new-cfg stubs.
    //
    // Note: rom and vrom are deliberately NOT torn down here. They are
    // process-scoped singletons (no per-config state); their object nodes
    // outlive any specific emulator instance and are reclaimed at process
    // exit. Calling rom_delete here would break checkpoint reload, where
    // system_destroy(old) runs *after* system_create(new) has already
    // pinned a fresh emulator that still references the rom object.
    root_uninstall_if(config);

    // The active machine going with nothing in its place (quit, shut down)
    // ends a recording: the file is finalised while the machine still exists.
    // A replace keeps it: the recording carries on over the next machine.
    if (global_emulator == config && !s_replacing)
        recorder_machine_gone();

    // The keyboard object goes with the root teardown: it is per machine, and
    // any typing still paced out on the scheduler is aimed at a machine that
    // is about to stop existing.
    host_input_delete(config->host_input);
    config->host_input = NULL;

    // Tear down the expansion buses before the peripherals, so cards --
    // which hold pointers to devices the substrate owns -- free cleanly
    // first.  NuBus cards hold cfg->via2 and friends; the Network
    // Servers' two 53C825As borrow cfg->scsi and machine.scsi2, so a card
    // outliving its bus is a use-after-free either way.  Both are no-ops
    // when the machine has no such bus.
    //
    // The order BETWEEN the two is not load-bearing: no profile declares
    // both nubus_slots and pci_slots, so a machine has at most one of
    // these.  Do not read a dependency into it.
    if (config->pci) {
        pci_root_delete(config->pci);
        config->pci = NULL;
    }
    // The buses PCI slot cards brought: their cards are gone, now them.
    for (int i = 0; i < CARD_SCSI_SLOTS; i++) {
        scsi_delete(config->card_scsi[i]);
        config->card_scsi[i] = NULL;
    }
    if (config->nubus) {
        nubus_delete(config->nubus);
        config->nubus = NULL;
    }

    // Delegate machine-specific teardown to the profile
    machine_teardown_bracket(config);

    // Free all tracked images (managed at the system level), and the list of
    // ejected ones: their deltas stay in the machine directory
    image_table_free(config);
    ejected_free(config);

    // The process-global pointer dies with the config it names.  This used to
    // be every caller's job: five sites remembered and one -- system_checkpoint_load's
    // failure path, which deliberately restores a DIFFERENT config -- did not,
    // which is what made the pattern look load-bearing rather than fragile.
    // `global_emulator` is read from roughly sixty places (system_scheduler,
    // system_cpu, system_memory, system_is_initialized, machine.c's attribute
    // getters, checkpoint_machine.c, iop_swim.c), so a caller that forgot left
    // all of them pointing at freed memory -- and system_is_initialized()
    // answering true for it.
    //
    // The guard matters for a build that failed: it was never installed, so
    // the global does not name it and must not be cleared.
    if (global_emulator == config)
        global_emulator = NULL;

    object_destroy(&config->irq_router_object);
    machine_nodes_destroy(config);
    machine_parts_free(config);
    free(config);
}

// Open `path` as the medium a bay on `bus` takes and fill in `slot` -- the
// image handle plus, on SCSI, the identity the device presents -- ready for
// a substrate's media_attach.  One open for every attach path: a hard disk
// as the closest catalog drive over a base+delta image, a CD-ROM read-only
// at 2048-byte blocks, a ProFile at its 532-byte block.  slot->unit is left
// 0 for the caller.  Returns false (and says why) when the file cannot be
// opened.
static bool media_open(media_bus_t bus, bool cdrom, const char *path, media_slot_t *slot) {
    *slot = (media_slot_t){.bus = bus};
    if (!path || !*path) {
        out_printf("Cannot attach: no image path\n");
        return false;
    }
    char err[256];
    if (bus == MEDIA_BUS_PROFILE) {
        slot->img =
            image_open_kind(path, &(image_open_opts_t){.kind = IMAGE_KIND_PROFILE, .writable = true}, err, sizeof err);
        if (!slot->img)
            out_printf("Failed to open ProFile image: %s\n", err);
        return slot->img != NULL;
    }
    if (cdrom) {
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
    slot->img = image_open_kind(path, &(image_open_opts_t){.kind = IMAGE_KIND_HD, .writable = true}, err, sizeof err);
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
        LOG(1, "media_open: drive catalog is empty; cannot attach %s", path);
        image_close(slot->img);
        slot->img = NULL;
        return false;
    }
    LOG(1, "Attaching SCSI drive: %s as %s %s (size: %llu bytes)", path, best->vendor, best->product,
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
// passes `config->scsi`.  The Apple Network Servers are the first machines
// with more than one:
// two fast/wide 53C825A channels carrying the backplane's bays between
// them, reachable as `machine.scsi` and `machine.scsi2`.  Passing the bus
// explicitly is what lets `machine.scsi2.attach_hd` mean what it says.
//
// A NULL bus is refused: the Lisa has no SCSI at all, and `hd=` on a Lisa
// used to hand NULL to scsi_add_device and crash the harness.
bool system_attach_scsi_hd(struct config *restrict config, struct scsi *bus, const char *filename, int scsi_id) {
    if (!bus) {
        out_printf("Cannot attach %s: this machine has no SCSI bus\n", filename);
        return false;
    }
    media_slot_t slot;
    if (!media_open(MEDIA_BUS_SCSI, false, filename, &slot))
        return false;
    slot.unit = scsi_id;
    if (system_media_attach_scsi_bus(config, bus, &slot) != 0) {
        image_close(slot.img);
        return false;
    }
    return true;
}

// Attach a SCSI CD-ROM on a named bus, in the drive the machine has there
// (the profile's model unless the configuration chose another); see
// system_attach_scsi_hd.
bool system_attach_scsi_cdrom(struct config *restrict config, struct scsi *bus, const char *filename, int scsi_id) {
    if (!bus) {
        out_printf("Cannot attach CD-ROM %s: this machine has no SCSI bus\n", filename);
        return false;
    }
    media_slot_t slot;
    if (!media_open(MEDIA_BUS_SCSI, true, filename, &slot))
        return false;
    slot.unit = scsi_id;
    if (system_media_attach_scsi_bus(config, bus, &slot) != 0) {
        image_close(slot.img);
        return false;
    }
    return true;
}

// === Media attach ===========================================================
//
// The standard substrate implementation over the machine's floppy module and
// its SCSI buses (found by role), bound
// into every Mac substrate's vtable (the Lisa implements its own: parallel
// FDC + ProFile).  It hands an opened image to the same device paths a fresh
// mount uses, minus the open-by-path step.

// Attach one opened medium to the running machine.  Returns 0 on success
// (the machine owns the handle), <0 when the medium cannot be attached (the
// caller must close the handle).
// The machine-level SCSI bus a media bus names (machine.scsi, machine.scsi2),
// or NULL for any other bus kind or a machine without it.
static scsi_t *media_scsi_bus(config_t *cfg, media_bus_t bus) {
    (void)cfg;
    switch (bus) {
    case MEDIA_BUS_SCSI:
        return system_scsi_bus("scsi");
    case MEDIA_BUS_SCSI2:
        return system_scsi_bus("scsi2");
    default:
        return NULL;
    }
}

int system_media_attach_std(config_t *cfg, const media_slot_t *slot) {
    switch (slot->bus) {
    case MEDIA_BUS_FLOPPY:
        if (sys_fd_insert(cfg, slot->unit, slot->img) != 0)
            return -1;
        config_add_image(cfg, slot->img);
        return 0;
    case MEDIA_BUS_SCSI:
    case MEDIA_BUS_SCSI2:
        return system_media_attach_scsi_bus(cfg, media_scsi_bus(cfg, slot->bus), slot);
    case MEDIA_BUS_CARD: {
        media_slot_t on_card = *slot;
        on_card.unit = slot->unit % CARD_SCSI_IDS; // the SCSI id on that card's bus
        return system_media_attach_scsi_bus(cfg, system_card_scsi_bus(cfg, slot->unit), &on_card);
    }
    default:
        return -1;
    }
}

// The SCSI bus of the PCI slot card a MEDIA_BUS_CARD unit names, or NULL.
struct scsi *system_card_scsi_bus(config_t *cfg, int unit) {
    int slot = unit / CARD_SCSI_IDS;
    if (!cfg || unit < 0 || slot >= CARD_SCSI_SLOTS)
        return NULL;
    char id[16];
    snprintf(id, sizeof id, "pci_%d", slot); // machine_card_scsi_buses' storage id
    return system_scsi_bus(id);
}

// Attach one opened medium to a named SCSI bus: a machine may have more than
// one visible bus, and a SCSI id does not identify a device on its own there
// (the Network Servers' two fast/wide channels).
int system_media_attach_scsi_bus(config_t *cfg, struct scsi *bus, const media_slot_t *slot) {
    if (!bus)
        return -1;
    // A CD-ROM drive is construction: a hard disk cannot replace one, or the
    // next checkpoint would hold a bus no restore of this machine can rebuild.
    if (slot->scsi_type != scsi_dev_cdrom && slot->unit >= 0 && scsi_device_is_cd_drive(bus, (unsigned)slot->unit)) {
        out_printf("Cannot attach %s at SCSI id %d: that is a CD-ROM drive (insert a CD there instead)\n",
                   slot->img ? image_get_filename(slot->img) : "the image", slot->unit);
        return -1;
    }
    config_add_image(cfg, slot->img);
    // A disc goes into the drive that is there: a CD-ROM drive seated at power-on
    // keeps its own model (a storage entry's "model" may differ from the
    // profile's default that media_open filled in).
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

// === Machine-level attach and eject ===========================
//
// One verb for "put this disk in that bay", whatever bus the bay is on: the
// one substrate dispatch (media_attach), fed by media_open.  Before,
// every caller branched on hd_bus itself and chose between scsi.attach_hd,
// scsi2.attach_hd and hd.attach (now hd.insert) -- and several chose wrong.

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

bool system_media_present_std(config_t *cfg, media_bus_t bus, int unit) {
    switch (bus) {
    case MEDIA_BUS_FLOPPY:
        return sys_fd_is_inserted(cfg, unit);
    case MEDIA_BUS_SCSI:
    case MEDIA_BUS_SCSI2:
        return system_media_present_scsi_bus(media_scsi_bus(cfg, bus), unit);
    case MEDIA_BUS_CARD:
        return system_media_present_scsi_bus(system_card_scsi_bus(cfg, unit), unit % CARD_SCSI_IDS);
    default:
        return false;
    }
}

int system_media_eject_std(config_t *cfg, media_bus_t bus, int unit) {
    switch (bus) {
    case MEDIA_BUS_FLOPPY:
        return (system_floppy() && unit >= 0 && floppy_drive_eject(system_floppy(), (unsigned)unit)) ? 0 : -1;
    case MEDIA_BUS_SCSI:
    case MEDIA_BUS_SCSI2:
        return system_media_eject_scsi_bus(media_scsi_bus(cfg, bus), unit);
    case MEDIA_BUS_CARD:
        return system_media_eject_scsi_bus(system_card_scsi_bus(cfg, unit), unit % CARD_SCSI_IDS);
    default:
        return -1;
    }
}

image_t *system_media_image_std(config_t *cfg, media_bus_t bus, int unit) {
    if (bus == MEDIA_BUS_CARD)
        return system_media_image_scsi_bus(system_card_scsi_bus(cfg, unit), unit % CARD_SCSI_IDS);
    return system_media_image_scsi_bus(media_scsi_bus(cfg, bus), unit);
}

image_t *system_media_image(config_t *cfg, media_bus_t bus, int unit) {
    const machine_substrate_t *sub = (cfg && cfg->machine) ? cfg->machine->substrate : NULL;
    if (!sub)
        return NULL;
    return sub->media_image ? sub->media_image(cfg, bus, unit) : system_media_image_std(cfg, bus, unit);
}

int system_media_attach_path(config_t *cfg, const media_bay_t *bay, bool cdrom, const char *path, char *err,
                             size_t errlen) {
    const machine_substrate_t *sub = (cfg && cfg->machine) ? cfg->machine->substrate : NULL;
    if (!sub || !sub->media_attach) {
        snprintf(err, errlen, "no machine is running");
        return -1;
    }
    if (sub->media_present && sub->media_present(cfg, bay->bus, bay->unit)) {
        snprintf(err, errlen, "%s is occupied; eject it first", bay->label ? bay->label : "the bay");
        return -1;
    }
    media_slot_t slot;
    if (!media_open(bay->bus, cdrom, path, &slot)) {
        snprintf(err, errlen, "cannot open '%s'", path ? path : "");
        return -1;
    }
    slot.unit = bay->unit;
    if (sub->media_attach(cfg, &slot) != 0) {
        image_close(slot.img);
        snprintf(err, errlen, "%s cannot take '%s'", bay->label ? bay->label : "the bay", path);
        return -1;
    }
    return 0;
}

int system_media_eject(config_t *cfg, media_bus_t bus, int unit) {
    const machine_substrate_t *sub = (cfg && cfg->machine) ? cfg->machine->substrate : NULL;
    if (!sub || !sub->media_eject)
        return -1;
    return sub->media_eject(cfg, bus, unit);
}

// The content id a checkpoint names a ROM by: its size and a CRC-64 of its
// bytes.
static void rom_content_id(char *out, size_t n, uint64_t size, uint64_t crc) {
    snprintf(out, n, "rom-%llu-%016llx", (unsigned long long)size, (unsigned long long)crc);
}

// Whether a file at `path` outlives the session (the browser's OPFS): a
// quick checkpoint may then name it rather than carry it.
static bool path_persists(const char *path) {
    return path && strncmp(path, "/opfs/", 6) == 0;
}

// Write the running machine's description, and the ROM it ran -- its bytes
// as they are in the machine's memory, never re-read from the file -- when
// the checkpoint must carry it: always in a consolidated checkpoint, and in
// a quick one unless the file it was booted from persists.
static void write_description(config_t *cfg, checkpoint_t *cp) {
    machine_description_t d;
    memcpy(&d, &cfg->description, sizeof d); // padding included: the description is written whole
    d.n_storage = cfg->n_storage;
    memcpy(d.storage, cfg->storage, sizeof d.storage);
    const uint8_t *rom = memory_rom_bytes(cfg->memory_map);
    uint32_t rom_size = memory_rom_size(cfg->memory_map);
    d.rom_size = rom_size;
    d.rom_crc64 = rom ? codec_crc64(0, rom, rom_size) : 0;
    rom_identity_t id;
    rom_identify_data(rom, rom_size, &id);
    snprintf(d.rom_id, sizeof d.rom_id, "%s", id.id);
    // The expansion slots as the machine was built, and the ROM each card
    // runs: always carried, since a card's ROM is small and the offers it was
    // found among are the host's, not the checkpoint's.
    const uint8_t *card_rom[MACHINE_SLOTS_MAX] = {0};
    memset(d.slots, 0, sizeof d.slots);
    memset(d.slot_roms, 0, sizeof d.slot_roms);
    d.n_slots = cfg->nubus ? nubus_seats(cfg->nubus, d.slots, MACHINE_SLOTS_MAX)
                : cfg->pci ? pci_seats(cfg->pci, d.slots, MACHINE_SLOTS_MAX)
                           : 0;
    for (int slot = 1, r = 0; slot < MACHINE_SLOTS_MAX; slot++) {
        const uint8_t *data = NULL;
        size_t size = 0;
        const char *path = NULL;
        bool has = cfg->nubus ? nubus_card_rom(cfg->nubus, slot, &data, &size, &path)
                   : cfg->pci ? pci_slot_rom(cfg->pci, slot, &data, &size)
                              : false;
        if (!has)
            continue;
        slot_rom_desc_t *e = &d.slot_roms[r];
        e->slot = slot;
        e->size = size;
        e->crc64 = codec_crc64(0, data, size);
        snprintf(e->path, sizeof e->path, "%s", path ? path : "");
        card_rom[r++] = data;
    }
    // The media: the description's section after the fixed part
    // (checkpoint_images.h), which reopens the ejected ones to describe them
    uint8_t *media = NULL;
    size_t media_len = 0;
    media_save_t *ms = media_save_begin(cfg, &media, &media_len);
    // The description: the media section's length, the media, the fixed part
    // (so a reader can tell the media -- host bookkeeping, paths and delta
    // instances -- from the machine's construction facts)
    uint32_t ml = (uint32_t)media_len;
    uint8_t *desc = ms ? malloc(sizeof ml + media_len + sizeof d) : NULL;
    if (!desc) {
        LOG(0, "Error: cannot describe the machine's media for the checkpoint");
        free(media);
        media_save_end(ms, NULL);
        checkpoint_set_error(cp);
        return;
    }
    memcpy(desc, &ml, sizeof ml);
    memcpy(desc + sizeof ml, media, media_len);
    memcpy(desc + sizeof ml + media_len, &d, sizeof d);
    checkpoint_write_description(cp, desc, sizeof ml + media_len + sizeof d);
    free(desc);
    free(media);
    for (int r = 0; r < MACHINE_SLOTS_MAX && d.slot_roms[r].slot; r++) {
        bool seen = false; // two cards running one ROM carry it once
        for (int q = 0; q < r && !seen; q++)
            seen = d.slot_roms[q].size == d.slot_roms[r].size && d.slot_roms[q].crc64 == d.slot_roms[r].crc64;
        if (seen)
            continue;
        char cid[64];
        rom_content_id(cid, sizeof cid, d.slot_roms[r].size, d.slot_roms[r].crc64);
        checkpoint_write_embedded(cp, cid, card_rom[r], (size_t)d.slot_roms[r].size);
    }
    bool hint_persists = path_persists(d.rom_path) && (!d.rom_path2[0] || path_persists(d.rom_path2));
    if (rom && (checkpoint_get_kind(cp) == CHECKPOINT_KIND_CONSOLIDATED || !hint_persists)) {
        char cid[64];
        rom_content_id(cid, sizeof cid, d.rom_size, d.rom_crc64);
        checkpoint_write_embedded(cp, cid, rom, rom_size);
    }
    // Each ejected medium's storage, a file of the checkpoint's own
    media_save_end(ms, cp);
}

// Save current machine state to a checkpoint file.
// STATUS_OK on success; STATUS_E_NOENT with no machine, STATUS_E_IO when the
// file cannot be opened, written or finished.
status_t system_checkpoint(const char *filename, checkpoint_kind_t kind) {
    if (!global_emulator) {
        LOG_WITH(log_register_category("ckpt"), 0, "Error: no emulator instance to checkpoint");
        return STATUS_E_NOENT;
    }
    double start_time = host_time_ms();

    checkpoint_t *checkpoint = checkpoint_open_write(filename, kind);
    if (!checkpoint) {
        LOG_WITH(log_register_category("ckpt"), 0, "Error: failed to open checkpoint file for writing: %s", filename);
        return STATUS_E_IO;
    }

    // What the machine is, then every part of it, each under its name
    // (machine_parts.h).
    write_description(global_emulator, checkpoint);
    machine_parts_save(global_emulator, checkpoint);

    if (checkpoint_has_error(checkpoint)) {
        LOG_WITH(log_register_category("ckpt"), 0, "Error: failed to write checkpoint");
        checkpoint_close(checkpoint);
        return STATUS_E_IO;
    }

    // A consolidated checkpoint is published (renamed into place) here.
    if (!checkpoint_close(checkpoint)) {
        LOG_WITH(log_register_category("ckpt"), 0, "Error: failed to finish checkpoint %s", filename);
        return STATUS_E_IO;
    }

    double elapsed_ms = host_time_ms() - start_time;
    // Ambient by default — the browser's background auto-saves land here
    // every ~15 s and used to spam the terminal. `log.set ckpt 1`
    // restores the line; the status bar gets its own push (em_main.c).
    LOG_WITH(log_register_category("ckpt"), 1, "Checkpoint saved to %s (%.2f ms)", filename, elapsed_ms);
    return STATUS_OK;
}

// The largest card ROM a description may name (a PCI expansion ROM is at most
// 256 KB; a NuBus declaration ROM chip less).
#define SLOT_CARD_ROM_MAX (256u * 1024u)

// Free the card ROMs read_description gave a restore's build options.
static void machine_build_opts_free_slot_roms(machine_build_opts_t *o) {
    for (int i = 0; i < MACHINE_SLOTS_MAX; i++) {
        free((void *)o->slot_rom[i].data);
        free((void *)o->slot_rom[i].path);
        o->slot_rom[i] = (rom_image_t){0};
    }
    media_list_free(o->media);
    o->media = NULL;
}

// Read a checkpoint's description into build options: the model to build,
// its RAM, its floppy drives, options, storage and built-in monitor, and
// its ROM -- the bytes the checkpoint carries, else the file the machine was
// booted from, if that still holds the same bytes.  Everything is checked as
// a boot checks it.  Returns the profile, or NULL (having said why); *rom is
// the caller's to free.
static const hw_profile_t *read_description(checkpoint_t *cp, const char *filename, machine_build_opts_t *o,
                                            uint8_t **rom) {
    log_category_t *cat = log_register_category("ckpt");
    *o = machine_build_opts_default();
    *rom = NULL;
    size_t len = 0;
    uint8_t *raw = checkpoint_read_description(cp, &len);
    // [media length][media][the fixed part] (write_description)
    uint32_t media_len = 0;
    if (raw && len >= sizeof media_len)
        memcpy(&media_len, raw, sizeof media_len);
    if (!raw || len < sizeof media_len || media_len > len - sizeof media_len ||
        len - sizeof media_len - media_len != sizeof(machine_description_t)) {
        LOG_WITH(cat, 0, "Error: checkpoint %s has no machine description this build reads", filename);
        free(raw);
        return NULL;
    }
    machine_description_t *d = malloc(sizeof *d);
    if (!d) {
        free(raw);
        return NULL;
    }
    memcpy(d, raw + sizeof media_len + media_len, sizeof *d);
    o->media = media_list_parse(raw + sizeof media_len, media_len);
    free(raw);
    if (!o->media) {
        LOG_WITH(cat, 0, "Error: checkpoint %s cannot be restored: its list of media is corrupt", filename);
        free(d);
        return NULL;
    }
    // Every string terminated, every count in range: the description is a
    // value off disk
    d->model[sizeof d->model - 1] = '\0';
    d->rom_id[sizeof d->rom_id - 1] = '\0';
    d->rom_path[sizeof d->rom_path - 1] = '\0';
    d->rom_path2[sizeof d->rom_path2 - 1] = '\0';
    d->builtin_monitor[sizeof d->builtin_monitor - 1] = '\0';
    const hw_profile_t *profile = machine_find(d->model);
    const char *why = NULL;
    if (!profile)
        why = "it names no model this build has";
    else if (!hw_profile_ram_option_allowed(profile, d->ram_kb))
        why = "its RAM size is not one the model offers";
    else if (d->n_floppies < 0 || d->n_floppies > profile_floppy_count(profile))
        why = "its floppy drive count is not one the model has";
    else if (d->n_options < 0 || d->n_options > MACHINE_OPTIONS_MAX || d->n_storage < 0 ||
             d->n_storage > MACHINE_STORAGE_MAX || d->builtin_sense > MACHINE_SENSE_NONE)
        why = "it is corrupt";
    else if (d->rom_size != profile->rom_size)
        why = "its ROM is not the model's ROM size";
    if (why) {
        LOG_WITH(cat, 0, "Error: checkpoint %s cannot be restored: %s ('%s')", filename, why, d->model);
        machine_build_opts_free_slot_roms(o);
        free(d);
        return NULL;
    }
    // The ROM: carried, or found where the machine was booted from it
    char cid[64];
    rom_content_id(cid, sizeof cid, d->rom_size, d->rom_crc64);
    uint8_t *bytes = malloc((size_t)d->rom_size);
    bool have = bytes && checkpoint_read_embedded(cp, cid, bytes, (size_t)d->rom_size);
    if (bytes && !have && !checkpoint_has_error(cp) && d->rom_path[0]) {
        size_t n = 0;
        uint8_t *f =
            d->rom_path2[0] ? rom_load_lisa_pair(d->rom_path, d->rom_path2, &n) : rom_read_file(d->rom_path, &n, true);
        if (f && n == d->rom_size && codec_crc64(0, f, n) == d->rom_crc64) {
            memcpy(bytes, f, n);
            have = true;
        }
        free(f);
    }
    if (!have) {
        LOG_WITH(cat, 0,
                 "Error: checkpoint %s needs the ROM it was saved with (id %s, %llu bytes), which it does not carry "
                 "and %s%s no longer holds",
                 filename, d->rom_id[0] ? d->rom_id : "unknown", (unsigned long long)d->rom_size,
                 d->rom_path[0] ? d->rom_path : "(no file)", d->rom_path2[0] ? " (with its pair)" : "");
        machine_build_opts_free_slot_roms(o);
        free(bytes);
        free(d);
        return NULL;
    }
    // The build options, as the saved machine's build resolved them.  The
    // paths are copied into the ROM image's own storage: the description is
    // freed below, and system_create keeps the path as the ROM's file.
    static char path[MACHINE_DESC_PATH_MAX], path2[MACHINE_DESC_PATH_MAX];
    snprintf(path, sizeof path, "%s", d->rom_path);
    snprintf(path2, sizeof path2, "%s", d->rom_path2);
    o->ram_kb = d->ram_kb;
    o->rom = (rom_image_t){.data = bytes, .size = (size_t)d->rom_size, .path = path, .path2 = path2[0] ? path2 : NULL};
    o->n_floppies = d->n_floppies;
    o->n_options = d->n_options;
    memcpy(o->options, d->options, sizeof o->options);
    for (int i = 0; i < o->n_options; i++) {
        o->options[i].id[sizeof o->options[i].id - 1] = '\0';
        o->options[i].value[sizeof o->options[i].value - 1] = '\0';
    }
    o->storage_given = true;
    o->n_storage = d->n_storage;
    memcpy(o->storage, d->storage, sizeof o->storage);
    for (int i = 0; i < o->n_storage; i++) {
        o->storage[i].bus[sizeof o->storage[i].bus - 1] = '\0';
        o->storage[i].model[sizeof o->storage[i].model - 1] = '\0';
    }
    o->builtin_sense = d->builtin_sense;
    o->builtin_connected = d->builtin_connected != 0;
    snprintf(o->builtin_monitor, sizeof o->builtin_monitor, "%s", d->builtin_monitor);
    // The slots as the saved machine was built: its definite seats, which the
    // buses take as they stand, and the ROM each card ran.
    if (d->n_slots < 0 || d->n_slots > MACHINE_SLOTS_MAX) {
        LOG_WITH(cat, 0, "Error: checkpoint %s cannot be restored: its slot table is corrupt", filename);
        machine_build_opts_free_slot_roms(o);
        free(bytes);
        free(d);
        return NULL;
    }
    o->slots_definite = true;
    o->n_slots = d->n_slots;
    memcpy(o->slots, d->slots, sizeof o->slots);
    for (int i = 0; i < o->n_slots; i++) {
        slot_opts_t *e = &o->slots[i];
        e->card[sizeof e->card - 1] = '\0';
        e->video_mode[sizeof e->video_mode - 1] = '\0';
        e->custom_mode[sizeof e->custom_mode - 1] = '\0';
        e->rom[sizeof e->rom - 1] = '\0';
        e->monitor[sizeof e->monitor - 1] = '\0';
        if (e->n_options < 0 || e->n_options > SLOT_OPTIONS_MAX)
            e->n_options = 0;
        for (int k = 0; k < e->n_options; k++) {
            e->options[k].key[sizeof e->options[k].key - 1] = '\0';
            e->options[k].value[sizeof e->options[k].value - 1] = '\0';
        }
    }
    for (int r = 0; r < MACHINE_SLOTS_MAX && d->slot_roms[r].slot; r++) {
        slot_rom_desc_t *e = &d->slot_roms[r];
        e->path[sizeof e->path - 1] = '\0';
        char cid[64];
        rom_content_id(cid, sizeof cid, e->size, e->crc64);
        uint8_t *card = (e->slot > 0 && e->slot < MACHINE_SLOTS_MAX && e->size && e->size <= SLOT_CARD_ROM_MAX &&
                         !o->slot_rom[e->slot].data)
                            ? malloc((size_t)e->size)
                            : NULL;
        if (!card || !checkpoint_read_embedded(cp, cid, card, (size_t)e->size) ||
            codec_crc64(0, card, (size_t)e->size) != e->crc64) {
            LOG_WITH(cat, 0, "Error: checkpoint %s cannot be restored: it does not carry slot %d's card ROM", filename,
                     e->slot);
            free(card);
            machine_build_opts_free_slot_roms(o);
            free(bytes);
            free(d);
            return NULL;
        }
        o->slot_rom[e->slot] =
            (rom_image_t){.data = card, .size = (size_t)e->size, .path = e->path[0] ? strdup(e->path) : NULL};
    }
    *rom = bytes;
    free(d);
    return profile;
}

// Load a saved checkpoint.  `filename` NULL or empty auto-loads the latest
// valid background checkpoint.
//
// The "probe" subcommand this used to carry is now system_checkpoint_probe():
// it was reached by string-matching argv[1], and since the typed method passed
// the USER'S PATH as argv[1], `checkpoint.load("probe")` ran a probe instead
// of loading a file called probe.  That collision goes with the argv[] layer.
int system_checkpoint_load(const char *filename) {
    char auto_buf[1024];
    if (!filename || !*filename) {
        const char *auto_path = find_valid_checkpoint_path();
        if (!auto_path) {
            LOG(0, "No valid checkpoint found");
            return 1;
        }
        snprintf(auto_buf, sizeof(auto_buf), "%s", auto_path);
        LOG(1, "Auto-loading checkpoint: %s", auto_buf);
        filename = auto_buf;
    }

    // 1. Validate, with the running machine untouched: the file's header,
    // build and index (checkpoint_open_read), the description and the ROM it
    // names (read_description), the framing of every part, and every image
    // the checkpoint names (opened read-only), and -- for a family the build
    // engine builds -- a block for every object the description makes, each
    // one its class can read (machine_validate).  A failure here is the common
    // one -- a file damaged, an image gone or changed -- and changes nothing.
    log_category_t *cat = log_register_category("ckpt");
    checkpoint_t *checkpoint = checkpoint_open_read(filename);
    if (!checkpoint) {
        LOG_WITH(cat, 0, "Error: failed to open checkpoint file for reading: %s", filename);
        return -1;
    }
    machine_build_opts_t build_opts;
    uint8_t *rom = NULL;
    const hw_profile_t *profile = read_description(checkpoint, filename, &build_opts, &rom);
    if (!profile || !checkpoint_validate_records(checkpoint) ||
        !mac_checkpoint_probe_images(checkpoint, build_opts.media) ||
        !machine_validate(checkpoint, profile->substrate->build,
                          &(machine_build_params_t){.profile = profile, .opts = &build_opts})) {
        LOG_WITH(cat, 0, "Error: checkpoint %s cannot be restored; the running machine is untouched", filename);
        free(rom);
        machine_build_opts_free_slot_roms(&build_opts);
        checkpoint_close(checkpoint);
        return -1;
    }

    // 2. Destroy the running machine, 3. build the saved one.  A failure from
    // here on (the host out of memory, a file gone between the probe and the
    // open) leaves no machine.
    system_replace_begin();
    config_t *new_config = system_create(profile, &build_opts, checkpoint);
    free(rom); // copied into the ROM region
    machine_build_opts_free_slot_roms(&build_opts); // the cards copied theirs; the media are open
    // A part no constructor read belongs to a machine other than the one
    // built.
    const char *unread = new_config ? checkpoint_unread_part(checkpoint) : NULL;
    if (unread && !checkpoint_has_error(checkpoint)) {
        LOG_WITH(cat, 0,
                 "Error: checkpoint does not match the machine: its part '%s' has no place in the %s built from it",
                 unread, profile->name);
        checkpoint_set_error(checkpoint);
    }
    if (!new_config || checkpoint_has_error(checkpoint)) {
        LOG(0, "Error: Failed to read checkpoint");
        checkpoint_close(checkpoint);
        system_destroy(new_config);
        system_replace_failed();
        return -1;
    }
    checkpoint_close(checkpoint);
    LOG_WITH(cat, 1, "Checkpoint restored from %s", filename);

    // The new machine becomes the active one.  The caller is a typed method
    // on the emulator thread: object nodes and commands are process-wide,
    // not per-config, and nothing between here and the job's entry point
    // keeps a config pointer across this call.
    system_install(new_config, true, platform_pacing());

    // The swap selected the memory map's supervisor view; a CPU saved in
    // user mode re-picks its own only when it next runs, so until then every
    // debugger read (debug.disasm, the memory views) went through the wrong
    // privilege -- on a Lisa, the wrong MMU context, reading $FFFF.
    if (new_config->cpu)
        cpu_select_active_view(new_config->cpu);

    // Force a one-shot screen redraw so the restored framebuffer appears
    platform_force_redraw();

    // The scheduler came back in the run state it was saved in: a machine
    // checkpointed while running runs again on the platform's next frame.
    if (scheduler_is_running(new_config->scheduler))
        LOG(1, "Checkpoint was saved while running - the scheduler is restored running");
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

// Attach a SCSI hard-disk image at `scsi_id`. Returns 0 / negative.
int system_hd_attach(const char *path, int scsi_id) {
    return do_attach_hd(path, scsi_id);
}

// ...on a NAMED bus (NULL = the machine's primary one).
int system_hd_attach_on(struct scsi *bus, const char *path, int scsi_id) {
    return do_attach_hd_on(bus, path, scsi_id);
}

// Create a blank SCSI hard-disk image sized per `size_str` (a drive
// model, human size, or byte count). Returns 0 / negative.

// The node that decodes a bus's slots (see machine_profile.h).
struct object *machine_slot_holder(config_t *cfg, int kind, int bus) {
    if (!cfg || kind < 0 || kind >= MACHINE_SLOTS_KINDS || bus < 0 || bus >= MACHINE_SLOT_BUSES)
        return NULL;
    return cfg->slot_holder[kind][bus];
}

// Name the node that decodes a bus's slots (see machine_profile.h).
void machine_set_slot_holder(config_t *cfg, int kind, int bus, struct object *node) {
    if (!cfg || kind < 0 || kind >= MACHINE_SLOTS_KINDS || bus >= MACHINE_SLOT_BUSES)
        return;
    for (int b = 0; b < MACHINE_SLOT_BUSES; b++)
        if (bus < 0 || b == bus)
            cfg->slot_holder[kind][b] = node;
}
