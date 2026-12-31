// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// system.h
// Public interface for system setup and configuration.

#ifndef SYSTEM_H
#define SYSTEM_H

// === Includes ===
#include "machine_params.h"
#include <stdbool.h>
#include <stddef.h>

#include "checkpoint.h"
#include "common.h"
#include "debug.h"
#include "image.h"
#include "image_kind.h"
#include "keyboard.h"
#include "machine_profile.h" // media_slot_t
#include "scheduler.h"
#include "status.h"

// Forward typedefs that includers of this header rely on (machine code uses
// them without including each device's header).
struct ram;
typedef struct ram ram_t;
struct sound;
typedef struct sound sound_t;
struct rtc;
typedef struct rtc rtc_t;
struct memory;
typedef struct memory memory_map_t;
struct memory_interface;
typedef struct memory_interface memory_interface_t;
struct cpu;
typedef struct cpu cpu_t;
struct via;
typedef struct via via_t;
struct mouse;
typedef struct mouse mouse_t;
struct keyboard;
typedef struct keyboard keyboard_t;
struct scc;
typedef struct scc scc_t;
struct scsi;
typedef struct scsi scsi_t;
struct floppy;
typedef struct floppy floppy_t;

// Forward declaration for hw_profile_t (defined in machine.h)
struct hw_profile;
typedef struct hw_profile hw_profile_t;

// Opaque emulator configuration handle
struct config;
typedef struct config config_t;

// === Generic Machine Lifecycle ===

// Create an emulator instance for the given machine profile.
// If checkpoint is non-NULL, device state is restored from that checkpoint.
// There is one machine at a time: a boot or a load destroys the running
// machine first (system_replace_begin), and the new one is built in place as
// the running machine.  Returns it, or NULL -- with nothing left of it, and
// no machine -- when it could not be built.  system_install then announces
// it.  `desc` is the machine's description (description.h, machine_params.h),
// which the machine takes (freed with it, or here on a failure); `res` the
// bytes it names by content, which the build copies.  machine_boot_apply's
// resolver and the checkpoint restore's both produce them.
config_t *system_create(const hw_profile_t *profile, machine_desc_t *desc, const machine_resources_t *res,
                        checkpoint_t *checkpoint);

// Replacing the machine: announce machine_replacing, stop the running
// machine and destroy it (no-op with none).  Called once everything that can
// be checked without a machine has been; a recording carries over.
void system_replace_begin(void);

// The replacement could not be built: there is no machine.  Ends a recording
// and emits machine_shut_down.
void system_replace_failed(void);

// Announce the machine system_create built -- the machine label, the
// subsystems' per-machine nodes, the AppleTalk cable, the machine_booted
// event.  `restored`: the machine came from a checkpoint.  `pacing`: the host's pacing setting, which the machine
// runs under from its first frame.
struct host_pacing;
void system_install(config_t *cfg, bool restored, const struct host_pacing *pacing);

// Destroy an emulator instance: call machine teardown and free all resources.
void system_destroy(config_t *config);

// Shut the active machine down: stop it, take it out of the active slot and
// destroy it, so no machine is left (machine.created is false) until the
// next machine.boot or checkpoint.load.  Emits the machine_shut_down event.
// False when no machine is active.
bool system_shut_down(void);

// Save current machine state to a checkpoint file.
// STATUS_OK on success; STATUS_E_NOENT with no machine, STATUS_E_IO when the
// file cannot be opened, written or finished.
status_t system_checkpoint(const char *filename, checkpoint_kind_t kind);
// Whether the machine was running when the last restored checkpoint was
// saved (the file's annotation, not machine state; a restored machine is
// stopped and its caller decides).
bool system_checkpoint_loaded_was_running(void);
// A quick checkpoint of the running machine to `filename`, renamed over
// `publish_to` once the I/O worker has written it (inline without one);
// `done` hears how the publish ended (system_quick_checkpoint's policy,
// checkpoint_machine.h).
status_t system_checkpoint_publish(const char *filename, const char *publish_to, checkpoint_published_fn done);

// Command handlers for checkpoint operations
// Checkpoint load / probe.  These replace the retired
// cmd_load_checkpoint(argc, argv), which the typed checkpoint.* methods
// reached by building a fake argv[] and then string-matching their arguments
// back out of it.
int system_checkpoint_load(const char *filename); // NULL/empty = auto-load latest

// The reset levels (machine_profile.h).  Declared without
// __attribute__((weak)): system_machine_reset and system_reset_devices carry
// it on their definitions in system.c, so a test that links a stub
// (tests/unit/support/stub_system.c) overrides them with an ordinary strong
// definition; system_machine_power_cycle is a plain definition.
//
// Level 2 -- a machine reset: the board's /RESET net plus the CPU back to its
// reset vector.  The reset button, machine.reset(), Finder > Restart, the
// Cuda's CMD_RESET, a double bus fault (HALT -> GLU RESET).
void system_machine_reset(void);

// Level 3 -- a power cycle: the machine stays standing, RAM goes cold, and
// everything else is a level-2 reset.  No device is freed or rebuilt, so the
// non-volatile stores, the RTC counter, mounted media and latched switches
// survive for the hardware's own reason: nothing destroyed them.
void system_machine_power_cycle(void);

// The machine switches its own supply off (soft power: Shut Down through the
// board's power pin, the Egret's or Cuda's PwrDown, the Lisa's COPS): the CPU
// executes nothing more, the run in progress ends, and the page hears of it
// (a `power` state event) and says "Powered off".  RAM, PRAM and the media
// stay as they are; system_machine_power_cycle (machine.restart, the page's
// Power on) switches it on again.  system_power_off_pulse is the same as a
// pulse receiver, for a board to connect to its power-off output.
void system_power_off(void);
void system_power_off_pulse(void *context, uint32_t word);
// True while the machine is switched off (system_power_off)
bool system_powered_off(void);

// Level 1 -- the bus /RESET line asserted by the 68k RESET instruction: each
// object of the machine's tree on the net reset by its own lifecycle
// (object_life_t.reset), leaving the CPU core (registers / caches / MMU)
// untouched.  The boot ROM relies on this during a warm restart.
void system_reset_devices(void);

// The 68k RESET instruction (OP_RESET): system_reset_devices, with the CPU
// running on from the next instruction rather than going to its vector.
void system_reset_instruction(void);
// True while a RESET instruction's pulse is on the net: what a board brings
// back for the CPU's vector fetch is not wanted by a CPU that runs on.
bool system_reset_cpu_runs_on(void);

// Accessors for the ACTIVE machine's subsystems.  Naming convention: an
// accessor is the bare noun (system_scheduler, system_cpu, system_display),
// an action is a verb phrase (system_machine_reset, system_install) -- no
// get_ prefix.  Each answers NULL when no machine is active.  A constructor
// uses the cfg it was given, not these: while system_create builds a machine
// they assert (GS_ASSERT, so not in a GS_FAST build).

// System-level scheduler accessor: returns the current scheduler object
scheduler_t *system_scheduler(void);

// System-level memory accessor: returns the current memory object
memory_map_t *system_memory(void);

// System-level debug accessor: returns the current debugger object
debug_t *system_debug(void);

// System-level CPU accessor: returns the current CPU object
cpu_t *system_cpu(void);

// Main-CPU debug interface accessor: the vtable the
// debugger routes PC/disasm/translate through, populated by system_create
// from whichever core is the machine's main CPU.  NULL before a machine is
// built.  The pointed-to struct lives inside config_t (stable until destroy).
struct cpu_debug_if;
const struct cpu_debug_if *system_cpu_debug_if(void);

// The active machine configuration (NULL before setup).  Asserts that no
// machine is being built; constructors use their own cfg.
config_t *system_config(void);
// The machine that exists, the one being built included, without the
// assertion: for observers that may run during a build (a log line's PC
// decoration, the debugger's watches) and the build engine itself
// (machine_build_config).  NULL before setup.
config_t *system_running(void);
// How many times the board's /RESET net has been asserted
// (system_reset_devices: the guest's RESET instruction, machine.reset,
// machine.restart): an observer that samples now and then sees from a
// change that the machine went back through its boot code in between.
uint32_t system_reset_count(void);

// Forward declaration; full definition in peripherals/display.h.
struct display;
typedef struct display display_t;

// The active display after its pixels were made current: a card whose
// frame lives elsewhere (the Voodoo2 under the WebGPU takeover) reads
// it back first.  Use this, not system_display(), before READING bits.
display_t *system_display_synced(void);

// System-level display accessor: returns the active display descriptor for
// whichever machine is currently booted, or NULL if no display is available.
// Consumers read fresh each frame; the renderer additionally consumes
// (reads and clears) the per-resource dirty flags on display_t to decide
// what to re-upload.  Pointer identity is stable across the machine's
// lifetime; the pointed-to fields are live-mutable.
display_t *system_display(void);
// The same for machine `cfg` (NULL: none), and with its pixels made current.
display_t *system_display_of(config_t *cfg);
// The reads the machine's drives have served, all kinds together
// (system_drive_io_counts).
uint64_t system_disk_reads(void);
// Whether the monitor is plugged into something, even if it scans nothing yet
// (system_display is NULL until a card's ROM or driver has set its mode).
bool system_display_connected(void);

// Why the last boot left a display card's seat empty (the line the resolver
// printed: a card whose ROM is not offered), or "" when it left none.  Set by
// the slot resolver (machine_slots.c), read by a platform that shows a
// machine with no screen.
void system_set_display_note(const char *note);
const char *system_display_note(void);
display_t *system_display_synced_of(config_t *cfg);

// Check if emulator is initialized and running
bool system_is_initialized(void);

// Return the model_id of the current machine, or NULL if none is active
const char *system_machine_model_id(void);

// Whether the current machine's main CPU is a PowerPC (false with none)
bool system_cpu_is_ppc(void);

#endif // SYSTEM_H
