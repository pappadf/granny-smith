// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// core_init.h
// Process bootstrap: everything that must exist before the first request
// is served, independent of any machine.

#ifndef GS_CORE_INIT_H
#define GS_CORE_INIT_H

// Bring up the process-lifetime core: the thread latches, logging, the job
// layer, the shell, the object root with its top-level methods, and the
// singleton namespaces that have pre-boot surfaces (rom, machine, catalog,
// files, ...).  Call once, on the emulator thread, before any request;
// later calls do nothing.  Returns 0, or a negative errno when the shell did not come up
// (the platform must then not open its mailbox).
int core_init(void);

// One-time global initialisation: logging categories, image system, the
// AppleTalk network.
void system_init(void);

// Publish the directory the default "Shared" AppleShare volume serves (NULL
// or "": none) on the AppleTalk network.  Called once, at startup, after
// system_init; the share stays for every machine that plugs in.
void system_set_default_share(const char *path);

#endif // GS_CORE_INIT_H
