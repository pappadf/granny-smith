// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// System accessor stubs for unit tests
// Routes system_*() calls to the active test context via the harness API.

#include "display.h"
#include "harness.h"
#include "scheduler.h"
#include "stub_event_type.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Forward declarations
typedef struct scheduler scheduler_t;
typedef struct debug debug_t;
typedef struct rtc rtc_t;
typedef void (*event_callback_t)(void *source, uint64_t data);

// Machine-container stub. The real machine_object() lives in
// machines/machine.c, which unit suites do not link; hardware *_init code
// (cpu.c, memory.c) calls it to find its parent node. Returning NULL is safe:
// object_attach(NULL, child) is a no-op, so the cpu/memory objects simply go
// unattached in unit tests (which exercise them via their C structs, not the
// object tree). Kept free of object_root() so suites that link this stub
// without object.c (e.g. coff) still link.
struct object;
struct object *machine_object(void) {
    return NULL;
}
void machine_set_active_label(const char *name) {
    (void)name;
}

// System accessor stubs that use the harness context
memory_map_t *system_memory(void) {
    test_context_t *ctx = test_get_active_context();
    return ctx ? test_get_memory(ctx) : NULL;
}

cpu_t *system_cpu(void) {
    test_context_t *ctx = test_get_active_context();
    return ctx ? test_get_cpu(ctx) : NULL;
}

scheduler_t *system_scheduler(void) {
    // No scheduler in test harness
    return NULL;
}

debug_t *system_debug(void) {
    // No debugger in test harness
    return NULL;
}

rtc_t *system_rtc(void) {
    // No RTC in test harness — cmd_set_time guards on NULL and exits cleanly
    return NULL;
}

// Stub display descriptor — unit tests don't render but a few code paths
// (debug.c screen.* methods) reach for system_display(); return a 1bpp
// 512x342 descriptor pointing at the harness framebuffer when present.
display_t *system_display(void) {
    static display_t synth = {
        .width = 512,
        .height = 342,
        .stride = 512 / 8,
        .format = PIXEL_1BPP_MSB,
        .bits = NULL,
        .clut = NULL,
        .clut_len = 0,
    };
    test_context_t *ctx = test_get_active_context();
    const uint8_t *bits = ctx ? test_get_framebuffer(ctx) : NULL;
    if (bits != synth.bits) {
        synth.bits = bits;
        synth.fb_dirty = true;
    }
    return bits ? &synth : NULL;
}

struct cpu_debug_if;
const struct cpu_debug_if *system_cpu_debug_if(void) {
    return NULL; // unit harnesses have no main-CPU debug interface
}

bool system_is_initialized(void) {
    // Return true if we have an active context
    return test_get_active_context() != NULL;
}

struct event;

// Scheduler stubs for mouse automation commands
struct event *scheduler_new_cpu_event_ex(scheduler_t *sched, sched_event_t ev_, uint64_t data, uint64_t cpu_cycles,
                                         uint64_t ns_delay, bool periodic) {
    event_callback_t callback = stub_ev_callback(ev_);
    (void)callback;
    void *source = stub_ev_source(ev_);
    (void)source;
    (void)periodic;
    (void)sched;
    (void)callback;
    (void)source;
    (void)data;
    (void)cpu_cycles;
    (void)ns_delay;
    return 0;
}

sched_event_t scheduler_new_event_type(scheduler_t *sched, void *source, const char *name, event_callback_t callback) {
    (void)sched;
    (void)source;
    (void)name;
    (void)callback;
    return stub_event_type(source, name, callback);
}

void remove_event(scheduler_t *sched, sched_event_t ev_) {
    event_callback_t callback = stub_ev_callback(ev_);
    (void)callback;
    void *source = stub_ev_source(ev_);
    (void)source;
    (void)sched;
    (void)callback;
    (void)source;
}

bool has_event(scheduler_t *sched, sched_event_t ev_) {
    event_callback_t callback = stub_ev_callback(ev_);
    (void)callback;
    (void)sched;
    (void)callback;
    return false;
}

void scheduler_forget_source(scheduler_t *sched, void *source) {
    (void)sched;
    (void)source;
}

void remove_event_by_data(scheduler_t *sched, sched_event_t ev_, uint64_t data) {
    event_callback_t callback = stub_ev_callback(ev_);
    (void)callback;
    void *source = stub_ev_source(ev_);
    (void)source;
    (void)sched;
    (void)callback;
    (void)source;
    (void)data;
}

// Scheduler-tracked instruction counter — referenced by cpu.c's
// `cpu.instr_count` attribute. The unit tests don't drive the
// scheduler so the live counter is irrelevant; return 0.
uint64_t cpu_instr_count(void) {
    return 0;
}

// Cycle counter stub — referenced by the PPC core's RTC/DEC derivation,
// which is unreachable in the harness (no time binding) but must link.
uint64_t scheduler_cpu_cycles(scheduler_t *sched) {
    (void)sched;
    return 0;
}

// /RESET-line stub: the single-step CPU test executes the RESET opcode, which
// calls system_reset_devices().  No emulator peripherals exist in the isolated
// harness, so this is a no-op.  Weak so a suite that must observe the pulse
// (m68k_vectors counts them for the `rsto` element) can override it.
void __attribute__((weak)) system_reset_devices(void) {}
void __attribute__((weak)) system_reset_instruction(void) {
    system_reset_devices();
}

// Level-2 machine reset stub: a suite that links a device which can restart
// the machine (the Cuda's CMD_RESET) without system.c gets a no-op.  The real
// definitions in system.c are weak, so these override them where both link.
void system_machine_reset(void) {}

// Keyboard stub for key injection command
typedef enum { key_up, key_down } key_event_t;
void system_keyboard_update(key_event_t event, int key) {
    (void)event;
    (void)key;
}

// Mouse stub for automation command
void system_mouse_update(bool button_down, int dx, int dy) {
    (void)button_down;
    (void)dx;
    (void)dy;
}

// Mouse move stubs for set-mouse debugger command
bool system_mouse_move(int dx, int dy) {
    (void)dx;
    (void)dy;
    return false;
}

bool system_mouse_pending_adb(int *dx, int *dy) {
    if (dx)
        *dx = 0;
    if (dy)
        *dy = 0;
    return false;
}

// ROM identification stub (used by cmd_rom in memory.c)
typedef struct rom_info rom_info_t;
struct rom_identity;
const rom_info_t *rom_identify_data(const uint8_t *data, size_t size, struct rom_identity *out) {
    (void)data;
    (void)size;
    (void)out;
    return NULL;
}

// An eject closes the image the bay held (ejected_release, media.c).
// The harness has no machine: the suite that made the image closes it.
struct config;
struct image;
__attribute__((weak)) struct config *system_running(void) {
    return NULL;
}
__attribute__((weak)) void ejected_release(struct config *cfg, struct image *image) {
    (void)cfg;
    (void)image;
}

// The sprint channel's storage is scheduler.c's (scheduler.h); a suite that
// links the memory slow paths and the CPU without the scheduler gets this one.
__attribute__((weak)) sprint_io_t g_sprint_io;
