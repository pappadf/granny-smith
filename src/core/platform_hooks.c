// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// platform_hooks.c
// The weak defaults of the platform seams (platform_hooks.h): each models a
// host that has none of the thing, and a platform that has it links a strong
// definition of the same name.

#include "platform_hooks.h"

#include <string.h>

// A new machine is the active one (machine.boot, checkpoint.load).  The host
// re-bases whatever it samples from the machine: nothing it observed of the
// previous machine is compared with this one (the page's MIPS sample, headless
// --max-cycles' count).  The weak default serves a host that samples nothing.
__attribute__((weak)) void platform_machine_attached(void) {}

// The browser's memfs scratch: test media uploaded under /tmp/ keep their
// deltas in the image scratch root (also /tmp), preserving memfs-only I/O.
// The headless build shares the rule, which is why it is the default.
__attribute__((weak)) bool platform_path_is_volatile(const char *path) {
    return path && strncmp(path, "/tmp/", 5) == 0;
}

// The host filesystem persists.
__attribute__((weak)) bool platform_storage_persistent(void) {
    return true;
}

// On the host filesystem, everything but the volatile scratch persists.
__attribute__((weak)) bool platform_path_persists(const char *path) {
    return path && *path && !platform_path_is_volatile(path) && platform_storage_persistent();
}

// Background-checkpoint auto state.  The headless build has no auto-checkpoint
// loop, so the defaults stub out; em_main.c overrides them to read/write the
// live `checkpoint_auto_enabled` flag.
__attribute__((weak)) bool platform_checkpoint_auto_get(void) {
    return false;
}

__attribute__((weak)) int platform_checkpoint_auto_set(bool enabled) {
    (void)enabled;
    return PLATFORM_E_UNSUPPORTED; // no auto-checkpoint loop on this platform
}

// Platform-specific entry points (see platform_hooks.h): the weak defaults say "not
// supported on this platform" (PLATFORM_E_UNSUPPORTED), and a platform that has the thing
// overrides them -- headless quit, wasm download.
__attribute__((weak)) int platform_quit(void) {
    return PLATFORM_E_UNSUPPORTED; // the browser owns the page's lifecycle
}
__attribute__((weak)) int platform_download(const char *path) {
    (void)path;
    return PLATFORM_E_UNSUPPORTED; // no browser to hand a file to
}

// Host video-input seam: the defaults model "no camera attached" — the
// headless build drives capture from the deterministic machine.videoin
// sources instead; em_camera.c overrides these on WASM.
__attribute__((weak)) bool platform_video_in_connected(void) {
    return false;
}

__attribute__((weak)) int platform_video_in_frame(uint8_t *rgba) {
    (void)rgba;
    return -1;
}

__attribute__((weak)) void platform_video_in_state(bool active) {
    (void)active;
}

// Shared-memory wake seam (platform_hooks.h): no waiter on a native host.
__attribute__((weak)) void platform_wake(volatile uint32_t *word) {
    (void)word;
}

__attribute__((weak)) int platform_wait(volatile uint32_t *word, uint32_t expect, uint32_t timeout_ms) {
    (void)word;
    (void)expect;
    (void)timeout_ms;
    return -1;
}

// Host GPU-transport seam (platform_hooks.h): no GPU on a native host.
__attribute__((weak)) bool platform_gpu_available(void) {
    return false;
}

__attribute__((weak)) bool platform_gpu_attach(void *ctrl, uint32_t bytes) {
    (void)ctrl;
    (void)bytes;
    return false;
}

__attribute__((weak)) void platform_gpu_detach(void *ctrl) {
    (void)ctrl;
}

__attribute__((weak)) void platform_gpu_keepalive(void) {}

// Host audio-input seam: the defaults model "no microphone attached" —
// the headless build drives capture from the deterministic
// machine.audioin sources instead; a WASM override can trail.
__attribute__((weak)) bool platform_audio_in_connected(void) {
    return false;
}

__attribute__((weak)) bool platform_audio_in_frames(int16_t *lr, uint32_t frames, uint32_t rate) {
    (void)lr;
    (void)frames;
    (void)rate;
    return false;
}

__attribute__((weak)) void platform_audio_in_state(bool active) {
    (void)active;
}

__attribute__((weak)) void platform_audio_in_injected(const char *path) {
    (void)path;
}

__attribute__((weak)) bool platform_audio_in_debug(char *buf, size_t buflen) {
    (void)buf;
    (void)buflen;
    return false;
}

// Host audio output: no sink (headless).  Deterministic capture for
// golden-WAV tests lives core-side in audio_out.c, ahead of this boundary.
__attribute__((weak)) void platform_audio_open(uint32_t src_rate_hz, int channels) {
    (void)src_rate_hz;
    (void)channels;
}

__attribute__((weak)) void platform_audio_push(const int16_t *frames, int nframes, int vol_0_7) {
    (void)frames;
    (void)nframes;
    (void)vol_0_7;
}

__attribute__((weak)) void platform_audio_set_rate(uint32_t src_rate_hz) {
    (void)src_rate_hz;
}

// No host audio ring: the governor's audio signal is simply absent.
__attribute__((weak)) double platform_audio_ring_fill(void) {
    return -1.0;
}

// No screen of the host's own to redraw.
__attribute__((weak)) void platform_force_redraw(void) {}

// No host callstack to print.
__attribute__((weak)) void platform_print_host_callstack(void) {}

// No card ROMs kept beside the machine ROM.
__attribute__((weak)) void platform_offer_sibling_card_roms(const char *rom_path) {
    (void)rom_path;
}
