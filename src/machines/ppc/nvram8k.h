// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// nvram8k.h
// The 8 KB non-volatile store of the Old World Open Firmware machines: Grand
// Central's on TNT, Heathrow's on the beige G3.  One class, `nvram8k`, for
// both: the store is its own object (the chip that decodes it reads and
// writes the bytes), with the test lever's members (peek, poke, dump,
// snapshot, restore, clear, getenv, setenv, startup_disk).

#ifndef NVRAM8K_H
#define NVRAM8K_H

#include "of_nvram.h"

#include <stdbool.h>
#include <stdint.h>

struct class_desc;

// What a board's store starts as, and goes back to when the battery is
// pulled: its firmware's factory format (of_nvram_factory with `defaults`),
// or blank (the Network Server).
typedef struct nvram8k_params {
    const of_nvram_defaults_t *defaults; // the firmware's defaults (startup_disk writes with them too)
    bool blank; // a new board's store is all zeroes
} nvram8k_params_t;

// The store: its bytes first, so the chip that decodes it holds `bytes`.
typedef struct nvram8k {
    uint8_t bytes[OF_NVRAM_SIZE];
    nvram8k_params_t p;
} nvram8k_t;

// The class, built by the engine with nvram8k_params_t.
extern const struct class_desc nvram8k_class;

// Pull the battery: the store goes back to what a new board carries.
void nvram8k_clear(nvram8k_t *nv);

#endif // NVRAM8K_H
