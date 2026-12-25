// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// raster_float.h
// Float-to-integer conversions for guest-supplied values, shared by the PCI
// 3D rasterisers (the Voodoo2's setup engine, the Rage 128 and QuickDraw 3D
// walkers).
//
// A C cast of a float that is NaN or outside the target type's range is
// undefined behaviour: x86 returns the "integer indefinite" value, wasm
// saturates or traps depending on the build, and UBSan aborts.  Guest vertex
// data (and the gradients a sliver triangle divides out of it) reaches every
// value, so every such conversion goes through one of these helpers, which
// define the result on every host: NaN converts to 0, values beyond the
// range saturate, and everything else truncates toward zero as a cast does.

#ifndef RASTER_FLOAT_H
#define RASTER_FLOAT_H

// === Includes ===

#include <stdint.h>

// === Inline Helpers ===

// Truncate `v` toward zero into int32_t; NaN -> 0, out of range saturates.
static inline int32_t raster_f2i32(double v) {
    if (!(v == v))
        return 0;
    if (v >= 2147483647.0)
        return INT32_MAX;
    if (v <= -2147483648.0)
        return INT32_MIN;
    return (int32_t)v;
}

// Truncate `v` toward zero into int64_t; NaN -> 0, out of range saturates.
static inline int64_t raster_f2i64(double v) {
    if (!(v == v))
        return 0;
    if (v >= 9223372036854775807.0)
        return INT64_MAX;
    if (v <= -9223372036854775808.0)
        return INT64_MIN;
    return (int64_t)v;
}

// Truncate `v` toward zero into uint32_t; NaN and negatives -> 0, values
// beyond the range saturate.
static inline uint32_t raster_f2u32(double v) {
    if (!(v > 0.0))
        return 0;
    if (v >= 4294967295.0)
        return UINT32_MAX;
    return (uint32_t)v;
}

#endif // RASTER_FLOAT_H
