// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
//
// The DAVbus output port is a frame-credit gate: a tick converts elapsed
// scheduler cycles into frames at the codec rate, and the DBDMA engine
// drains exactly the frames granted.  What is pinned here:
//
// - a playback that starts after a long idle stretch gets credit for the
//   time since it started, not for the whole idle period (which the 100 ms
//   cap then handed out at once);
// - credit keeps pace with elapsed cycles while the program runs.
//
// davbus.c and awacs.c are linked against stubs: a settable cycle counter,
// a DBDMA engine that only holds the channel's port, and a host stream that
// counts the frames pushed.

#include "davbus.h"

#include "audio_in.h"
#include "audio_out.h"
#include "dbdma.h"
#include "object.h"
#include "scheduler.h"
#include "sound_surface.h"
#include "test_assert.h"

#include "stub_event_type.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

// ============================================================
// Stubs
// ============================================================

static uint64_t s_cycles; // the scheduler's cycle count
static event_callback_t s_tick_cb; // the armed tick, to fire by hand
static void *s_tick_src;
static int s_arms;

sched_event_t scheduler_new_event_type(struct scheduler *s, void *src, const char *en, event_callback_t cb) {
    (void)s;
    return stub_event_type(src, en, cb);
}
event_t *scheduler_new_cpu_event_ex(struct scheduler *s, sched_event_t ev, uint64_t data, uint64_t cycles, uint64_t ns,
                                    bool periodic) {
    (void)s, (void)data, (void)cycles, (void)ns, (void)periodic;
    s_tick_cb = stub_ev_callback(ev);
    s_tick_src = stub_ev_source(ev);
    s_arms++;
    return NULL;
}
uint64_t scheduler_cpu_cycles(struct scheduler *s) {
    (void)s;
    return s_cycles;
}

static dbdma_port_t s_port;
static bool s_active = true;
dbdma_port_t *dbdma_chan_port(dbdma_t *d, int chan) {
    (void)d, (void)chan;
    return &s_port;
}
void dbdma_kick(dbdma_t *d, int chan) {
    (void)d, (void)chan;
}
bool dbdma_active(dbdma_t *d, int chan) {
    (void)d, (void)chan;
    return s_active;
}

static uint64_t s_pushed;
static uint32_t s_rate;
void audio_out_open(uint32_t rate, int channels) {
    (void)channels;
    s_rate = rate;
}
void audio_out_set_rate(uint32_t rate) {
    s_rate = rate;
}
uint32_t audio_out_rate(void) {
    return s_rate;
}
void audio_out_push(const int16_t *frames, int nframes) {
    (void)frames;
    s_pushed += (uint64_t)nframes;
}
const uint32_t audio_atten_1p5db_x65536[16] = {65536, 65536, 65536, 65536, 65536, 65536, 65536, 65536,
                                               65536, 65536, 65536, 65536, 65536, 65536, 65536, 65536};

struct object *sound_object_new_as(struct object *node, const sound_surface_t *s, const char *cls) {
    (void)node, (void)s, (void)cls;
    return NULL;
}
void sound_object_delete(struct object *o) {
    (void)o;
}
void object_delete(struct object *o) {
    (void)o;
}

// ============================================================
// Helpers
// ============================================================

#define CPU_HZ 1000000u // 1 cycle = 1 us
#define RATE   44100u // sound-control rate code 0

static davbus_t g_regs;
static davbus_host_t g_host;

// The audio-in source the record channel fills from (audio_in.c), as a
// silent microphone: what the record channel delivers is the codec path's
// business here, the source's own is the audio_in suite's.
static struct audio_in_source *const s_ain = (struct audio_in_source *)&s_ain;
const uint32_t audio_in_adgain_x65536[16] = {65536};
audio_in_source_t *audio_in_source_new(struct object *parent, const audio_in_codec_t *codec) {
    (void)parent, (void)codec;
    return (audio_in_source_t *)s_ain;
}
void audio_in_source_delete(audio_in_source_t *src) {
    (void)src;
}
void audio_in_source_pull(audio_in_source_t *src, int16_t *stage, uint32_t nframes, uint32_t rate) {
    (void)src, (void)rate;
    memset(stage, 0, (size_t)nframes * 2 * sizeof *stage);
}
void audio_in_source_tap(audio_in_source_t *src, const int16_t *stage, uint32_t nframes, uint32_t rate,
                         uint32_t adgain) {
    (void)src, (void)stage, (void)nframes, (void)rate, (void)adgain;
}
void audio_in_source_meter(audio_in_source_t *src, const int16_t *stage, uint32_t nframes, uint32_t rate) {
    (void)src, (void)stage, (void)nframes, (void)rate;
}
void audio_in_apply_gain(int16_t *stage, uint32_t nframes, uint32_t gl, uint32_t gr) {
    (void)stage, (void)nframes, (void)gl, (void)gr;
}
void platform_audio_in_state(bool active) {
    (void)active;
}

static void fresh(void) {
    memset(&g_regs, 0, sizeof g_regs);
    memset(&g_host, 0, sizeof g_host);
    memset(&s_port, 0, sizeof s_port);
    s_cycles = 0;
    s_tick_cb = NULL;
    s_arms = 0;
    s_pushed = 0;
    s_active = true;
    g_host.regs = &g_regs;
    g_host.sched = (struct scheduler *)&g_host;
    g_host.dbdma = (dbdma_t *)&g_host;
    g_host.out_chan = 8;
    g_host.cpu_hz = CPU_HZ;
    davbus_register_events(&g_host);
    davbus_init(&g_host);
    davbus_connect(&g_host);
    davbus_reset(&g_host);
}

// Offer the port `frames` frames of silence; the frames it takes
static int offer(int frames) {
    static uint8_t buf[4 * 8192];
    memset(buf, 0, sizeof buf);
    return s_port.out(s_port.ctx, buf, frames * 4) / 4;
}

static void fire_tick(void) {
    ASSERT_TRUE(s_tick_cb != NULL);
    event_callback_t cb = s_tick_cb;
    s_tick_cb = NULL;
    cb(s_tick_src, 0);
}

// ============================================================
// Tests
// ============================================================

// Ten idle seconds, then a sound starts: the first tick, 5 ms later, grants
// those 5 ms of frames, not the 100 ms cap.
TEST(test_first_grant_after_idle_is_paced) {
    fresh();
    s_cycles = 10u * CPU_HZ; // ten seconds of nothing
    ASSERT_EQ_INT(offer(1024), 0); // no credit yet: the port stalls, the tick arms
    ASSERT_TRUE(s_tick_cb != NULL);
    s_cycles += 5000; // 5 ms
    fire_tick();
    int taken = offer(1024);
    ASSERT_EQ_INT(taken, (int)(5000ull * RATE / CPU_HZ)); // 220 frames
    davbus_teardown(&g_host);
}

// While the program runs, each tick grants the frames of the time since the
// last one, the remainder carried exactly.
TEST(test_credit_tracks_elapsed_cycles) {
    fresh();
    ASSERT_EQ_INT(offer(1), 0);
    uint64_t total = 0;
    for (int i = 0; i < 100; i++) {
        s_cycles += 5805;
        fire_tick();
        total += (uint64_t)offer(4096);
    }
    // 580,500 us at 44.1 kHz: 25,600.05 frames
    ASSERT_EQ_INT((int)total, 25600);
    ASSERT_EQ_INT((int)s_pushed, 25600);
    davbus_teardown(&g_host);
}

int main(void) {
    RUN(test_first_grant_after_idle_is_paced);
    RUN(test_credit_tracks_elapsed_cycles);
    printf("[PASS] All davbus tests passed\n");
    return 0;
}
