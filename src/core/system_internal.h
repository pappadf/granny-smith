// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// system_internal.h
// The config_t struct definition, for any code that builds or inspects a
// machine.
//
// This header exposes the full `struct config` layout: the engine hands
// `struct config *cfg` to every construct, so machine code (src/machines/)
// and the core devices, storage, debug and memory code that a construct or
// an object method reaches the machine through include it by design.
// Platform code (em_main.c, headless_main.c) must NOT include it -- it
// interacts with config_t only through the opaque handle in system.h.

#ifndef SYSTEM_INTERNAL_H
#define SYSTEM_INTERNAL_H

// Only the headers whose types config_t embeds by value: the profile and
// storage-device table (machine_profile.h), the description and its typed
// views (machine_params.h), cpu_debug_if_t (debug.h) and the handle typedefs
// (system.h).  The devices config_t points at are forward-declared -- in
// system.h, or below -- so a TU that dereferences one includes its header.
#include "debug.h"
#include "machine_params.h"
#include "machine_profile.h"
#include "system.h"

#include <stdint.h>

struct adb;
typedef struct adb adb_t;

struct card_slot;

struct irq_router;

// Full definition of the opaque config_t handle.
// The forward declaration (`struct config;`) in system.h makes this type
// visible externally; this definition adds the fields for internal use.
// Forward declaration — the PowerPC main-CPU core (src/core/cpu/ppc/).
struct ppc;

struct config {
    // The active machine's profile as its configuration has it (set by
    // system_create): the registry's, or `configured` when an option value
    // the description chooses puts a table of its own in place
    // (machine_profile_configure).
    const hw_profile_t *machine;
    hw_profile_t configured;
    // What the machine is: the description (description.h), every object's
    // construction parameters keyed by its path.  The build read it; it
    // follows the machine from then on (a run-time attach or eject edits
    // it), and a checkpoint writes it.  Owned.
    machine_desc_t *desc;
    // The debug-build consistency pass's lines and invariants (consistency.h)
    struct consistency *consistency;
    // The objects the build engine made, in construction order (machine_build.h)
    struct machine_built *built;
    int n_built, cap_built;
    struct machine_indexed {
        struct object *node;
        struct object *entry[16];
    } indexed[8]; // the entries of indexed nodes, scsi[n] say (machine_indexed_node)
    int n_indexed;
    // The machine's expansion slots by slot number (card_slots.h): each slot
    // object's record, which reaches its card.  NULL where none is declared.
    struct card_slot *card_slot[MACHINE_SLOTS_MAX];

    // Core CPU and memory subsystems.  Exactly one of cpu / ppc is non-NULL on
    // a built machine: the one the profile's cpu_model names
    // (cpu_arch_for_model).
    cpu_t *cpu; // 68K main CPU (NULL on PPC machines)
    struct ppc *ppc; // PowerPC main CPU (NULL on 68K machines)
    cpu_debug_if_t cpu_dbg; // main-CPU debug seam (populated by system_create)
    memory_map_t *memory_map;

    struct host_input *host_input;
    // machine.screen: the display the user sees (debug.h)
    struct screen *screen;

    debug_t *debugger;

    scheduler_t *scheduler;
    // The machine switched its own supply off (system_power_off) and has not
    // been switched on again (system_machine_power_cycle).  Checkpointed in
    // the file's header (checkpoint_set_powered_off).
    bool powered_off;

    // The 68k board's interrupt router (machine.interrupt_router), whose
    // state its object owns (machine_irq.h); NULL where the board routes
    // otherwise (the IIfx's OSS, the PowerPC interrupt controllers)
    struct irq_router *irq_router;
};

#endif // SYSTEM_INTERNAL_H
