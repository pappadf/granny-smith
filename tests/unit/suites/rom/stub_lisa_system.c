// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// Minimal system accessor stubs for the ROM identity unit test.
//
// We cannot link the shared support/stub_system.c here because it also stubs
// rom_identify_data(), which collides with the real rom.c under test. These
// tests never create a machine, so NULL returns are sufficient — the ROM
// identity / interleave paths exercised here don't touch the machine.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct memory memory_map_t;
typedef struct cpu cpu_t;
typedef struct rtc rtc_t;

memory_map_t *system_memory(void) {
    return NULL;
}

// Machine-container stub (see support/stub_system.c). rom.c / memory.c call
// machine_object() to find their parent node; NULL is safe because
// object_attach(NULL, child) is a no-op and these tests never walk the tree.
struct object;
struct object *machine_object(void) {
    return NULL;
}
void machine_set_active_label(const char *name) {
    (void)name;
}

// memory.c's slow path delegates to the Lisa segment MMU when g_lisa_mmu is
// set.  These tests never install one (g_lisa_mmu stays NULL, so the delegate
// branch is never taken), but the symbols must resolve at link time.
typedef struct lisa_mmu lisa_mmu_t;
lisa_mmu_t *g_lisa_mmu = NULL;

uint8_t lisa_mmu_read8(uint32_t addr, bool supervisor) {
    (void)addr;
    (void)supervisor;
    return 0;
}
uint16_t lisa_mmu_read16(uint32_t addr, bool supervisor) {
    (void)addr;
    (void)supervisor;
    return 0;
}
uint32_t lisa_mmu_read32(uint32_t addr, bool supervisor) {
    (void)addr;
    (void)supervisor;
    return 0;
}
void lisa_mmu_write8(uint32_t addr, bool supervisor, uint8_t value) {
    (void)addr;
    (void)supervisor;
    (void)value;
}
void lisa_mmu_write16(uint32_t addr, bool supervisor, uint16_t value) {
    (void)addr;
    (void)supervisor;
    (void)value;
}
void lisa_mmu_write32(uint32_t addr, bool supervisor, uint32_t value) {
    (void)addr;
    (void)supervisor;
    (void)value;
}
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

rtc_t *system_rtc(void) {
    return NULL;
}

// memory.translate asks the CPU's debug interface when there is no 68K MMU;
// this harness has no CPU.
struct cpu_debug_if;
const struct cpu_debug_if *system_cpu_debug_if(void) {
    return NULL;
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

// rom.c names the running machine's ROM in its description
// (system_describe_rom, system_path_holds_rom): no machine runs here.
struct config;
struct config *system_config(void) {
    return NULL;
}
int vfs_normalise_path(const char *in, char *out, size_t cap) {
    (void)in;
    (void)out;
    (void)cap;
    return -1;
}
// The description the ROM is named in (description.c, machine_params.c):
// never reached, as no machine is described here.
#include "description.h"
#include "machine_params.h"
desc_node_t *desc_root(const machine_desc_t *d) {
    (void)d;
    return NULL;
}
const value_t *desc_get(const desc_node_t *n, const char *key) {
    (void)n;
    (void)key;
    return NULL;
}
void desc_set(desc_node_t *n, const char *key, value_t v) {
    (void)n;
    (void)key;
    value_free(&v);
}
void rom_content_id(char *out, size_t n, uint64_t size, uint64_t crc64) {
    (void)size;
    (void)crc64;
    if (n)
        out[0] = '\0';
}

// The sprint channel's storage is scheduler.c's (scheduler.h), which this
// suite does not link; memory.c's slow paths reach it.
#include "scheduler.h"
sprint_io_t g_sprint_io;
