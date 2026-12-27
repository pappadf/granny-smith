// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// platform.h
// The one platform header: what core code may assume of any host -- the
// libc headers every target has and its clock.  The host seams the core
// calls (audio, redraw, card-ROM offers, ...) are core's own contract,
// src/core/platform_hooks.h, which a core file that calls one includes; the
// generic helpers (MIN/MAX, the bit scans) are in src/core/common.h.
//
// Every target -- the browser (wasm), headless, the tools and the unit tier
// -- includes this, and each supplies only its clock, as `platform_clock.h`
// on its include path.  There used to be a copy per target, and they had
// drifted: the wasm copy hand-rolled the bit scans the headless one got from
// the compiler, both carried a mutex, a thread id, drive-activity enums and a
// tick counter nothing used, and the unit tier and the tools each kept a
// third and fourth.

#ifndef PLATFORM_H
#define PLATFORM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The target's clock: host_time_ms().
#include "platform_clock.h"

#endif // PLATFORM_H
