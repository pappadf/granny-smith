// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// Lisa segment-MMU link stubs for the `cpu` unit-test harness.
//
// The cpu harness links the real src/core/memory/memory.c, whose slow path
// delegates to the Lisa segment MMU when g_lisa_mmu != NULL (see lisa_mmu.h).
// These tests never install a Lisa MMU (g_lisa_mmu stays NULL, so the delegate
// branch is never taken), but the symbols must resolve at link time.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct lisa_mmu lisa_mmu_t;
lisa_mmu_t *g_lisa_mmu = NULL;

uint32_t lisa_mmu_debug_read(uint32_t addr, unsigned size, bool supervisor) {
    (void)addr;
    (void)size;
    (void)supervisor;
    return 0;
}
bool lisa_mmu_debug_write(uint32_t addr, unsigned size, bool supervisor, uint32_t value) {
    (void)addr;
    (void)size;
    (void)supervisor;
    (void)value;
    return false;
}
uint32_t lisa_mmu_debug_read_phys(uint32_t phys, unsigned size, bool *ok) {
    (void)phys;
    (void)size;
    if (ok)
        *ok = false;
    return 0;
}
int lisa_mmu_debug_view_set(int view) {
    (void)view;
    return -1;
}
