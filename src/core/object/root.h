// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// root.h
// The `emu` root class, created once with the root.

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

#ifdef __cplusplus
}
#endif

#endif // GS_OBJECT_ROOT_H
