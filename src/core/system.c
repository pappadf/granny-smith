// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// system.c
// The running machine: its lifecycle (create, install, replace, shut down,
// destroy), its power and reset levels, the accessors that reach it, and
// saving it to and restoring it from a checkpoint (which is a replace: the
// restored machine is built in place of the running one).  Machine-specific
// construction lives in the machine's family (src/machines/), reached
// through the build engine.  The neighbouring subsystems have their own
// files: host input (host_input.c), the display a machine shows
// (display_class.c), its media (storage/media.c), the
// checkpoint directory's files and quick-save policy
// (storage/checkpoint_machine.c), process start-up (core_init.c), the ROM's
// description entry (rom.c).

#include "system_internal.h" // full config_t definition (includes system.h transitively)

#include "appletalk.h"
#include "card_slots.h"
#include "checkpoint.h"
#include "checkpoint_machine.h"
#include "codec.h"
#include "consistency.h"
#include "cpu.h"
#include "description.h"
#include "display_class.h" // screen_init, screen_delete
#include "gs_assert.h"
#include "host_input.h"
#include "image_class.h"
#include "log.h"
#include "machine_profile.h"
#include "media.h"
#include "memory.h"
#include "out.h"
#include "platform.h"
#include "platform_hooks.h"
#include "ppc.h" // ppc_debug_if (the PPC main-CPU debug seam)
#include "rom.h"
#include "scheduler.h"
#include "status.h"
#include "event/event.h"
#include "record/record.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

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
#define ASSERT_NOT_BUILDING(name) ((void)s_building) // read, so a fast build keeps the flag "used"
#else
#define ASSERT_NOT_BUILDING(name)                                                                                      \
    do {                                                                                                               \
        if (s_building) {                                                                                              \
            s_building = false;                                                                                        \
            GS_ASSERTF(false, "%s() during a machine build: a constructor uses its cfg", name);                        \
        }                                                                                                              \
    } while (0)
#endif

// Hardware RESET line: calls the machine's reset handler to reinitialize
// peripherals.  On SE/30: VIA1 re-enables ROM overlay, MMU disabled.
// LEVEL 2 -- a machine reset: the reset button, Finder > Restart, the Cuda's
// CMD_RESET, a double bus fault.  Bus reset plus the CPU back to its vector,
// which is the entire difference from level 1.
//
// One entry point does both halves, in the order the hardware imposes: the
// overlay must be back before the vectors at $0/$4 are read.  The bus half
// alone would leave the CPU executing from wherever it was (a guest Cuda
// CMD_RESET is how System 7.5 restarts an AV machine): RAM yanked out from
// under $00000000 with the machine still running.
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

static bool s_reset_cpu_runs_on; // a RESET instruction's pulse (system_reset_cpu_runs_on)

__attribute__((weak)) void system_reset_instruction(void) {
    s_reset_cpu_runs_on = true;
    system_reset_devices();
    s_reset_cpu_runs_on = false;
}

bool system_reset_cpu_runs_on(void) {
    return s_reset_cpu_runs_on;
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
        struct object *o = object_at_path(bays[i].bay);
        const class_desc_t *cls = o ? object_class(o) : NULL;
        if (cls && cls->name)
            desc_set_class(desc_find(cfg->desc, bays[i].bay), cls->name);
    }
    return true;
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
    // The profile with the tables the configuration's options bring
    profile = machine_profile_configured(profile, desc, &cfg->configured);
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
    int built = machine_build(cfg, checkpoint, profile->family, &params);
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
    event_emitf(GS_EVENT_STATE, "{\"event\":\"machine_shut_down\",\"failed\":true}");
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
    // On, or restored switched off: either way the page may have shown the other
    event_emitf(GS_EVENT_STATE, "{\"event\":\"power\",\"state\":\"%s\"}", cfg->powered_off ? "off" : "on");
    platform_machine_attached();
    // Host-observed state is pulled now, from the new machine's objects: its
    // devices push only a run-time change, never from a constructor or a
    // load.  A machine without the device states it off.
    platform_video_in_state(host_observed("video_in", "capturing"));
    platform_audio_in_state(host_observed("audio_in", "listening"));
    // A recording carries on over the new machine: a cut, or its next segment
    recorder_machine_attached(restored);
}

uint64_t system_disk_reads(void) {
    uint64_t reads[DRIVE_KIND_COUNT], writes[DRIVE_KIND_COUNT], sum = 0;
    system_drive_io_counts(reads, writes);
    for (int k = 0; k < DRIVE_KIND_COUNT; k++)
        sum += reads[k];
    return sum;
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
// saved machine's paths, which in another browser hold nothing.  The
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

static status_t checkpoint_save(const char *filename, checkpoint_kind_t kind, const char *publish_to,
                                checkpoint_published_fn done);

// Save current machine state to a checkpoint file.
// STATUS_OK on success; STATUS_E_NOENT with no machine, STATUS_E_IO when the
// file cannot be opened, written or finished.
status_t system_checkpoint(const char *filename, checkpoint_kind_t kind) {
    return checkpoint_save(filename, kind, NULL, NULL);
}

// A quick save to `filename`, renamed over `publish_to` once written (see the header).
status_t system_checkpoint_publish(const char *filename, const char *publish_to, checkpoint_published_fn done) {
    return checkpoint_save(filename, CHECKPOINT_KIND_QUICK, publish_to, done);
}

// Save the running machine to `filename`; a quick save with `publish_to` is
// renamed over that file once written (`done` hears how it ended).
static status_t checkpoint_save(const char *filename, checkpoint_kind_t kind, const char *publish_to,
                                checkpoint_published_fn done) {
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
        checkpoint_set_publish(checkpoint, publish_to, done);

    // What the machine is, then the block of every object of it that has
    // one, each under its path (checkpoint_blocks.h).
    // Whether it was running is the caller's annotation, not machine state.
    checkpoint_set_was_running(checkpoint,
                               global_emulator->scheduler && scheduler_is_running(global_emulator->scheduler));
    checkpoint_set_powered_off(checkpoint, global_emulator->powered_off);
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
    // every ~15 s, too often for the terminal. `log.set class=checkpoint level=2`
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
        return -EINVAL;
    }
    const hw_profile_t *profile = NULL;
    machine_resources_t res;
    machine_desc_t *desc = read_description(checkpoint, filename, &profile, &res);
    machine_slots_t *slots = desc ? malloc(sizeof *slots) : NULL;
    bool valid = slots && machine_desc_slots(desc, &res, slots) && checkpoint_validate_records(checkpoint) &&
                 media_probe(checkpoint, desc);
    if (valid) {
        hw_profile_t configured;
        machine_build_params_t params =
            build_params(machine_profile_configured(profile, desc, &configured), desc, &res, slots);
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
        return -EINVAL;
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
        return -EINVAL;
    }
    s_loaded_was_running = checkpoint_was_running(checkpoint);
    new_config->powered_off = checkpoint_powered_off(checkpoint);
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
