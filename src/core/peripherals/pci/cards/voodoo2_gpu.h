// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// voodoo2_gpu.h
// The WebGPU takeover's translator
// (docs/internals/core/peripherals/pci/cards/voodoo2.md, "The WebGPU takeover"):
// the raster pthread's GPU mode.  Private to voodoo2_raster.c, which
// owns the thread and hands every command here under the "webgpu"
// backend; this unit decides whether the GPU (engaged) or the normative
// walker (bring-up, fallbacks, device loss) draws it.  The wire
// protocol to the browser's GPU worker is voodoo2_gpu_protocol.h; the
// host transport is the platform_gpu_* seam in platform_hooks.h.

#ifndef VOODOO2_GPU_H
#define VOODOO2_GPU_H

#include "voodoo2_raster.h"

struct v2_gpu;
typedef struct v2_gpu v2_gpu_t;

// Allocate the shared region and attach the browser's GPU worker to it
// (blocks up to a few seconds for the attach).  NULL when no transport
// exists (native builds, no WebGPU adapter, or the attach timed out) —
// the caller falls back to the plain thread backend.
v2_gpu_t *v2_gpu_create(v2_target_t *tgt);
// Disengage without readback, tell the worker to drop everything, free.
void v2_gpu_destroy(v2_gpu_t *g);
// Execute one command on the raster thread: translated to the GPU while
// engaged, run on the walker otherwise.
void v2_gpu_execute(v2_gpu_t *g, const v2_draw_state_t *st, v2_target_t *tgt, const v2_cmd_t *cmd);
// The queue ran dry: close the open draw range and publish it, so the
// GPU starts on what it has rather than waiting for the next command.
void v2_gpu_idle(v2_gpu_t *g);
// Is GPU mode engaged (the GPU presents the frames)?  Readable from any
// thread.
bool v2_gpu_engaged(const v2_gpu_t *g);
// One-line statistics, into `buf`.
const char *v2_gpu_stats(v2_gpu_t *g, char *buf, size_t n);

// What the translator hands the shader, for the per-stage test vectors
// (tests/unit/suites/voodoo2_stages) to hand it the same:
// one LOD level of TMU `tmu`'s texture as the GPU holds it, w*h texels of
// R, G, B, A bytes (the normative expansion of the shadow texture RAM)...
void v2gpu_level_rgba(const v2_tmu_state_t *tm, v2_target_t *tgt, int tmu, uint32_t lod, uint8_t *dst);
// ...and the uniform block of a draw (V2GPU_U_BYTES): the snapshot, the
// V2GPU_F_* flags and fill word, the colour target's size, and per TMU the
// first LOD level its texture holds and whether one is bound.
void v2gpu_build_uniform(uint32_t *u, const v2_draw_state_t *st, uint32_t flags, uint32_t fill, float tw, float th,
                         const uint32_t base_level[2], const bool bound[2]);

#endif // VOODOO2_GPU_H
