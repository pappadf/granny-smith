// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// The memory layer's write-watch marks (memory.h "Code-page coherence") for
// suites that link display.c without the memory layer: no region is ever
// registered, so display.c's frame tracking finds nothing to watch.  Weak,
// so a suite that links memory.c keeps the real ones.

#include "memory.h"

__attribute__((weak)) mem_code_region_t g_mem_code_regions[MEM_CODE_REGIONS_MAX];
__attribute__((weak)) int g_mem_code_region_count = 0;
__attribute__((weak)) uint32_t g_mem_map_generation = 0;
__attribute__((weak)) void (*g_mem_fb_written_hook)(const uint8_t *host, uint32_t len) = NULL;

__attribute__((weak)) int memory_code_region_register(uint8_t *base, uintptr_t size) {
    (void)base;
    (void)size;
    return -1;
}

__attribute__((weak)) void memory_code_page_mark_owner(const uint8_t *host_page, uint8_t owner) {
    (void)host_page;
    (void)owner;
}

__attribute__((weak)) void memory_code_page_unmark_owner(const uint8_t *host_page, uint8_t owner) {
    (void)host_page;
    (void)owner;
}
