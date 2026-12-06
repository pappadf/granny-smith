// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// root.h
// The `emu` root class, created once with the root, and the per-machine
// nodes a subsystem attaches through its registered install hook.

#ifndef GS_OBJECT_ROOT_H
#define GS_OBJECT_ROOT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct config;
struct object;

// Create the root with the `emu` class (the top-level methods) and attach
// the process singletons that hang off it directly (the shell namespace,
// predecode, jit).  Once, from core_init, before anything reads the root.
void root_init(void);

// A subsystem's per-machine nodes (machine.nubus, machine.pci): `install`
// runs when a machine is installed (root_machine_attach) and attaches its
// nodes with root_attach_stub; `uninstall` (may be NULL) runs when the
// machine is destroyed (root_machine_detach), after the stubs are freed, to
// drop what the subsystem kept about them.  Registering the same install
// twice is a no-op, so an init path may call this every time it runs.
typedef void (*root_install_fn)(struct config *cfg);
typedef void (*root_uninstall_fn)(void);
void root_register_install(root_install_fn install, root_uninstall_fn uninstall);

// Attach `o` under `parent` (NULL = the root) as a per-machine stub, freed by
// root_machine_detach.  Returns `o`, or NULL -- having freed it -- when its
// class is invalid or the stub table cannot grow.
struct object *root_attach_stub(struct object *parent, struct object *o);

// Run every registered install hook for the machine being installed.
void root_machine_attach(struct config *cfg);

// Free every per-machine stub and run the hooks' uninstalls.  Safe to call
// when nothing is attached.
void root_machine_detach(void);

#ifdef __cplusplus
}
#endif

#endif // GS_OBJECT_ROOT_H
