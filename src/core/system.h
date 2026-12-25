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
#include "drive_activity.h"
#include "image.h"
#include "image_kind.h"
#include "keyboard.h"
#include "machine_profile.h" // media_slot_t
#include "platform.h"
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

// The running machine's floppy module (its IWM, SWIM, SWIM III or New Age),
// found by role; NULL on a machine with none or with its own (the Lisa's FDC).
struct floppy *system_floppy(void);

// Open `path` as a medium of `kind` (IMAGE_KIND_HD, _CD or _PROFILE) for a
// bay and fill in `slot`: the image handle plus, for a SCSI or ATAPI target,
// the identity the device presents -- a hard disk as the closest catalog
// drive over a base+delta image (wrapped when it is a bare volume), a CD-ROM
// read-only at 2048-byte blocks in the profile's drive, a ProFile at its
// 532-byte block.  slot->unit is left 0 for the caller.  False (and says
// why) when the file cannot be opened.
struct media_slot;
bool system_media_open(image_kind_t kind, const char *path, struct media_slot *slot);
// Attach one opened medium to a SCSI bus at slot->unit.  0 attached (the
// bus owns the handle); <0 refused (the caller closes it).
int system_media_attach_scsi_bus(config_t *cfg, struct scsi *bus, const struct media_slot *slot);

// === Generic Machine Lifecycle ===

// One-time global initialisation: logging categories, image system, the
// AppleTalk network.
void system_init(void);

// Publish the directory the default "Shared" AppleShare volume serves (NULL
// or "": none) on the AppleTalk network.  Called once, at startup, after
// system_init; the share stays for every machine that plugs in.
void system_set_default_share(const char *path);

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

// Name `rom` by its content in the description's root (`rom`: its content
// id, size, CRC-64, checksum id, and the file(s) it came from as a hint).
void system_describe_rom(machine_desc_t *d, const rom_image_t *rom);

// True when a machine exists and its ROM was loaded from the file at `path`
// (absolute, normalised) or from one under it -- either chip of a Lisa
// pair.  files.rm and files.mv refuse such a path: a checkpoint names the
// ROM's file, and Resume needs it (E4-01).
bool system_path_holds_rom(const char *path);

// Why a hard disk cannot come out of its bay now, or NULL when it can: once
// the machine has run an instruction its guest may have the disk mounted,
// and pulling it out from under the Mac crashes it (E4-07).  Before the
// first instruction (a machine being configured) the bay's eject is the
// host's detach.  A disc and a floppy are the guest's to eject (and lock).
const char *system_hd_eject_refusal(void);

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

// Command handlers for checkpoint operations
// Checkpoint load / probe.  These replace the retired
// cmd_load_checkpoint(argc, argv), which the typed checkpoint.* methods
// reached by building a fake argv[] and then string-matching their arguments
// back out of it.
int system_checkpoint_load(const char *filename); // NULL/empty = auto-load latest
bool system_checkpoint_probe(void);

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
bool system_mouse_move(int dx, int dy);
bool system_mouse_pending_adb(int *dx, int *dy);
void system_keyboard_update(key_event_t event, int key);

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
// untouched.  Called from OP_RESET; the boot ROM relies on this during a warm
// restart.
void system_reset_devices(void);

// Accessors for the ACTIVE machine's subsystems.  Naming convention: an
// accessor is the bare noun (system_scheduler, system_cpu, system_display),
// an action is a verb phrase (system_machine_reset, system_install) -- no
// get_ prefix.  Each answers NULL when no machine is active.  A constructor
// uses the cfg it was given, not these (nothing checks it).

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

// The active machine configuration (NULL before setup).  One machine exists
// at a time, so this is also the running machine an observer (a log line's
// PC decoration) describes while another is being built; constructors use
// their own cfg.
config_t *system_config(void);
// Older names of system_config() and system_scheduler(), kept as calls of
// them (one implementation each) until the callers outside core move to the
// bare names.
config_t *system_running(void);
struct scheduler *system_running_scheduler(void);
// How many times the board's /RESET net has been asserted
// (system_reset_devices: the guest's RESET instruction, machine.reset,
// machine.restart): an observer that samples now and then sees from a
// change that the machine went back through its boot code in between.
uint32_t system_reset_count(void);

// Per-kind (DRIVE_KIND_*) sums of the attached images' read / write call
// counters, for the drive-activity lights (storage/drive_activity.h).
void system_drive_io_counts(uint64_t reads[DRIVE_KIND_COUNT], uint64_t writes[DRIVE_KIND_COUNT]);

// Host-input dispatch to what carries it on the machine (a Mac's ADB or
// M0110A by their roles, the Lisa's COPS as its input controller).  Each returns 0 when the machine took the request
// and -1 when it refused it (a key its keyboard has not got, a bad mouse mode) or no machine is running. `adb_code` is
// an ADB raw keycode (0x00-0x7F) -- the model's universal key identity, see machine_profile.h.  Resolve names with
// host_keymap_name_to_adb (host_keys.h) before calling.
int system_input_key(int adb_code, bool down);
// This machine's own keyboard wire byte; -1 if the machine has no raw form.
int system_input_key_raw(uint8_t byte);
int system_input_mouse_move(int x, int y, const char *mode);
int system_input_mouse_button(bool down, const char *mode);

// Forward declaration; full definition in nubus/display.h.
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

// Attach a read-only CD-ROM image on `bus` at `scsi_id`: opens the image,
// registers it as a SCSI device and prints the "Attaching CD-ROM" line.  The
// bus is explicit because a machine can have more than one -- the Apple
// Network Servers' two fast/wide 53C825A channels, where
// `machine.board.pci_bridge[0].scsi[1].bus.attach_cdrom` lands on the second.
// NULL bus: refused (no SCSI).
bool system_attach_scsi_cdrom(struct config *restrict config, struct scsi *bus, const char *filename, int scsi_id);
// Attach a writable SCSI hard disk image (base + delta) on `bus` at `scsi_id`,
// presented as the closest catalog drive.  NULL bus: refused (no SCSI).
bool system_attach_scsi_hd(struct config *restrict config, struct scsi *bus, const char *filename, int scsi_id);

// Typed object-model entry points for disk operations. The typed
// methods (floppy.drives[N].insert, scsi.attach_hd)
// call these directly. Each returns 0 on success, negative on error.
// `writable` is FD_WRITABLE_DEFAULT, 0 or 1: the default mounts writable
// unless the medium records its own write protection (a MOOF capture's
// INFO flag); 0 and 1 are the user's explicit choice and override it.
#define FD_WRITABLE_DEFAULT (-1)
int system_fd_insert(const char *path, int drive, int writable);
int system_hd_attach_on(struct scsi *bus, const char *path, int scsi_id);

// A bus's run-time attach_hd / attach_cdrom configured a device in the bay
// at canonical path `bay`, taking media of `type` (STORAGE_DEV_*): the
// description gains that bay (machine_params.h), so it stays when the
// medium is ejected and a checkpoint rebuilds it.  A bay the description
// already has is left as it is.  False when the description is full.
bool system_storage_add_bay(struct config *cfg, const char *bay, unsigned type);

// Checkpoints of the running machine, and finding media -- core, the same on
// every platform (system.c).  0 on success, non-zero on failure.
//
//   system_quick_checkpoint(reason, verbose, rate_limit)
//                            — save state.checkpoint in the machine's
//                              directory (tmp + rename), at most once per
//                              750 ms when rate-limited.  A status_t.
//   system_background_checkpoint(reason)
//                            — the same, unthrottled and verbose.
//   system_checkpoint_clear()    — delete the machine's checkpoint files.
//   system_register_machine(id, created)
//                            — set the machine identity that scopes its
//                              checkpoint directory.
//   system_find_media(dir, [dest])
//                            — find the first floppy image in `dir`,
//                              optionally copy it to `dest`; prints the
//                              path on success.
status_t system_quick_checkpoint(const char *reason, bool verbose, bool rate_limit);
int system_background_checkpoint(const char *reason);
int system_checkpoint_clear(void);
int system_register_machine(const char *machine_id, const char *created);
int system_find_media(const char *dir_path, const char *dest);

// The path of the active machine's current valid quick checkpoint
// (<machine_dir>/state.checkpoint from this build), in a static buffer, or
// NULL when there is none.
const char *find_valid_checkpoint_path(void);

#endif // SYSTEM_H
