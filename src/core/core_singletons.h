// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// core_singletons.h
// The process singletons core_init() installs, declared in one findable
// place.
//
// Only the singletons whose module has no header of its own for them are
// declared here, and each defining file includes this header, so the
// compiler checks every definition against its prototype.  The others
// (root_init, rom_init, checkpoint_init, recorder_init, pacing_init,
// files_init) are declared in their own modules' headers, which core_init.c
// includes.

#ifndef GS_CORE_SINGLETONS_H
#define GS_CORE_SINGLETONS_H

#ifdef __cplusplus
extern "C" {
#endif

// machine.c: the machine namespace and the catalog
void machine_init(void);
void catalog_init(void);
// log_class.c: the log node
void log_class_init(void);

#ifdef __cplusplus
}
#endif

#endif // GS_CORE_SINGLETONS_H
