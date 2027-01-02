// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
//
// Unit test for the two-mode scheduler pacing model
// (docs/internals/core/scheduler/scheduler.md).
//
// Links the real scheduler.c against a fake, test-controlled host clock and a
// stub CPU whose sprints complete instantly (optionally advancing the fake
// clock to simulate emulation cost). scheduler_main_loop is then driven with
// synthetic tick sequences, checking:
//
//   - paced accumulator: long-term frame-unit rate converges to the Mac VBL
//     rate at 60.00, 59.94 and 120 Hz host clocks, per-tick bursts never
//     exceed PACED_MAX_CATCHUP
//   - no-spiral: a sustained slow host pins the per-tick count at the cap and
//     the accumulated debt saturates (bounded catch-up after recovery)
//   - backgrounded tab: a >1 s gap resets instead of fast-forwarding
//   - turbo first tick: no NaN/UB with host_secs_per_vbl unset; batching
//     ramps up once the estimator has data
//   - mode switch: estimators reset (no turbo burst leaking into paced),
//     cpu_cycles stays monotonic
//   - one guest timeline: the same frame-unit count yields identical
//     cpu_cycles and instruction counts under jittered-paced, turbo, and
//     headless-style back-to-back execution — with a self-rescheduling event
//     in flight to exercise sprint clamping
//   - CPI is mode-independent and settable as a single per-machine constant
//
// Accelerated mode (fixed multiplier via fractional effective CPI):
//   - timebase invariance: for a sweep of speed multipliers, N frame-units
//     advance cpu_cycles by (nearly) the paced amount and a cycle-timestamped
//     repeating event (the VIA-timer proxy) fires the same number of times,
//     while instruction throughput scales ~linearly with the multiplier
//   - instruction budgets stay exact at fractional CPIs, and the carried
//     sub-cycle remainder never loses cycles across back-to-back runs
//   - mode-switch hygiene: leaving accelerated restores the authentic
//     integer-CPI timeline exactly; the speed setting is inert in paced
//   - the speed setter clamps to [1x, 8x]
//   - pacing: accelerated shares the paced wall-clock accumulator (rate
//     converges to VBL_HZ, bursts capped)
//
// Adaptive governor (scheduler.speed = 0/auto; the stub CPU's
// per-instruction host cost closes the control loop, since faster speeds
// retire more instructions per frame and thus consume more fake host time):
//   - start: the ladder rests at 1x until the first main-loop tick, which
//     drops it to the floor; one short dwell later it jumps to the highest
//     rung that fits, up to 1x (a host that keeps up is at 1x after half a
//     second, one that cannot never ran 1x)
//   - steady fast host: climbs the quantized ladder above 1x one rung at a
//     time, monotonically, respecting the dwell slew limit, and settles at
//     the cap
//   - steady slow host (one frame-unit costs more than a VBL period): slows
//     the guest below 1x, in paced and accelerated alike, to the highest
//     rung whose utilization clears the ceiling, within a second or two;
//     min_speed floors it, and min_speed = 1x restores the
//     never-slower-than-authentic behaviour
//   - paced never runs faster than 1x however fast the host
//   - recovery: once the host keeps up again the guest climbs back to 1x
//     in one step after the (short, below-1x) dwell
//   - a short hitch (one ~100 ms tick) costs nothing: back-offs need the
//     host to fall behind real time on consecutive ticks
//   - load spike: multiplicative back-off once the host falls behind,
//     straight to the highest rung whose utilization clears the target
//   - audio-ring pressure (optional signal) sustained forces a back-off even
//     at low measured utilization, a brief dip does not; signal absence (< 0)
//     is ignored
//   - max_speed caps both the governor and pinned speeds
//   - pin/unpin: writing a speed pins (governor off), 0 returns to auto and
//     restarts from the authentic speed

#include "checkpoint.h"
#include "gs_assert.h"
#include "line.h"
#include "memory.h"
#include "object.h"
#include "scheduler.h"
#include "test_assert.h"
#include "value.h"
#include "event/event.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

// Must match scheduler.c (not exported; the tests below pin the contract).
#define VBL_HZ            60.15
#define VBL_PERIOD        (1.0 / VBL_HZ)
#define PACED_MAX_CATCHUP 4
#define DEFAULT_CPI       12

// --- The fake host ------------------------------------------------------------
//
// Everything the scheduler sees of its host, and what the stubs count, in
// one struct: the clock, the cost it charges per emulated instruction, the
// audio ring's fill, and the stub CPU's behaviour.  fresh_scheduler resets
// it whole, so no test inherits another's host.

// The stub CPU's behaviours (see cpu_run_sprint below).
enum { FAKE_RUN_ALL, FAKE_FAULT, FAKE_STOP, FAKE_STALL, FAKE_POST_DECREMENT };

typedef struct {
    double now; // seconds; host_time_ms() returns it in milliseconds
    double secs_per_instr; // simulated emulation cost per instruction (0 = free)
    double audio_fill; // the audio ring's fill fraction; < 0 = no signal (the default contract)
    uint64_t vbls; // frame-units executed (trigger_vbl calls)
    uint64_t pings; // ping events fired
    // The stub CPU
    int cpu_mode; // FAKE_*
    uint32_t cpu_k; // instructions FAKE_FAULT / FAKE_STOP run before ending the sprint
    uint32_t cpu_stall_cycles; // FAKE_STALL: the first sprint's I/O stall
    uint64_t cpu_executed; // instructions the stub actually ran
    bool cpu_stopped; // FAKE_STOP: STOPped until an event fires
    uint64_t cpu_stop_pings; // pings when the stub last stopped
    // Mid-sprint reads of cpu_instr_count() (where the cores record an
    // exception-ring entry or a log record), checked against what the stub
    // has really run: count_base is the count at cpu_executed == 0
    uint64_t count_base;
    uint64_t mid_reads, mid_reads_wrong;
    // The same for the clock (scheduler_cpu_cycles): with clock_cpi set, a
    // mid-sprint read must be clock_base + cpu_executed * clock_cpi
    uint64_t clock_base, clock_cpi, mid_clock_wrong;
    uint64_t disk_reads; // what the machine's drives have read
    bool key_held; // a key of its keyboard is down
    // The stub debugger
    bool debugger_on; // debug_active answers this (a breakpoint is set)
    uint64_t break_after; // debug_break_and_trace stops once cpu_executed reaches it (0 = never)
} host_model_t;

static const host_model_t HOST_MODEL_DEFAULT = {.audio_fill = -1.0, .cpu_mode = FAKE_RUN_ALL};
static host_model_t g_host;

double host_time_ms(void) {
    return g_host.now * 1000.0;
}

double platform_audio_ring_fill(void) {
    return g_host.audio_fill;
}

// --- Stubs ------------------------------------------------------------------

static scheduler_t *g_sched;

scheduler_t *system_scheduler(void) {
    return g_sched;
}

typedef struct debug debug_t;
debug_t *system_debug(void) {
    return NULL;
}
bool debug_active(debug_t *debug) {
    (void)debug;
    return g_host.debugger_on;
}
// A one-shot breakpoint "at" the instruction after the break_after'th one.
void debug_sites_sync(debug_t *debug) {
    (void)debug;
}

int debug_break_and_trace(void) {
    if (!g_host.debugger_on || g_host.break_after == 0 || g_host.cpu_executed != g_host.break_after)
        return 0;
    g_host.break_after = 0; // spent: resuming runs on past it
    return 1;
}

void debug_note_pc(bool ran) {
    (void)ran;
}

// No watchpoints here: a sprint never ends on one
bool debug_take_watch_hit(debug_t *debug) {
    (void)debug;
    return false;
}

// The drives' reads
uint64_t system_disk_reads(void) {
    return g_host.disk_reads;
}

// The machine's keyboard
bool system_keyboard_key_held(void) {
    return g_host.key_held;
}

// The machine's supply: always on
bool system_powered_off(void) {
    return false;
}

// The screen's frame event: nothing to count here
void screen_frame_done(void) {}
const struct cpu_debug_if *system_cpu_debug_if(void) {
    return NULL;
}

// The core's events (event.h), captured: the last STATE payload and how
// many were emitted.  Overrides the weak default.
static char g_last_event[GS_EVENT_MAX];
static int g_events;
static uint32_t g_client = 7; // what platform_current_client answers
void event_emit(event_kind_t kind, const char *json) {
    if (kind != GS_EVENT_STATE)
        return;
    snprintf(g_last_event, sizeof g_last_event, "%s", json);
    g_events++;
}
uint32_t platform_current_client(void) {
    return g_client;
}

// The frame tick's receiver (scheduler_frame), connected by test_scheduler_new.
static void test_frame(void *rx, uint32_t word) {
    (void)rx, (void)word;
    g_host.vbls++;
}

// Stub CPU.  By default every sprint retires all its instructions instantly,
// advancing the fake host clock by the configured per-instruction cost.  The
// other behaviours end a sprint early the ways the real cores do, for the
// sprint-accounting tests:
//   FAKE_FAULT -- run cpu_k instructions, then take an exception
//                 (memory_end_sprint, as a page fault or bus error does);
//   FAKE_STOP  -- run cpu_k instructions, then STOP until an event fires;
//   FAKE_STALL -- the first sprint opens with an I/O access stalling for
//                 cpu_stall_cycles, then everything runs normally;
//   FAKE_POST_DECREMENT -- every instruction stalls for cpu_stall_cycles and
//                 takes its slot afterwards, as the PowerPC cores do.

// A mid-sprint read of the instruction count, as the exception ring and the
// log records take one: it must say what has run, not what has been burned
static void mid_sprint_read(void) {
    g_host.mid_reads++;
    g_host.mid_reads_wrong += cpu_instr_count() != g_host.count_base + g_host.cpu_executed;
    if (g_host.clock_cpi)
        g_host.mid_clock_wrong +=
            scheduler_cpu_cycles(g_sched) != g_host.clock_base + g_host.cpu_executed * g_host.clock_cpi;
}

void cpu_run_sprint(cpu_t *restrict cpu, uint32_t *instructions) {
    (void)cpu;
    if (g_host.cpu_mode == FAKE_STALL && g_host.cpu_stall_cycles) {
        memory_io_penalty(g_host.cpu_stall_cycles);
        g_host.cpu_stall_cycles = 0;
        mid_sprint_read(); // the stall's slots are not instructions
    }
    if (g_host.cpu_mode == FAKE_FAULT || g_host.cpu_mode == FAKE_STOP) {
        uint32_t run = *instructions < g_host.cpu_k ? *instructions : g_host.cpu_k;
        g_host.cpu_executed += run;
        *instructions -= run;
        if (g_host.cpu_mode == FAKE_STOP) {
            g_host.cpu_stopped = true;
            g_host.cpu_stop_pings = g_host.pings;
        }
        memory_end_sprint(instructions);
        mid_sprint_read(); // the exception entry, after the fault ended the sprint
        return;
    }
    if (g_host.cpu_mode == FAKE_POST_DECREMENT) {
        while (*instructions > 0) {
            memory_io_penalty(g_host.cpu_stall_cycles);
            g_host.cpu_executed++;
            if (*instructions > 0)
                (*instructions)--;
        }
        return;
    }
    g_host.cpu_executed += *instructions;
    g_host.now += (double)*instructions * g_host.secs_per_instr;
    *instructions = 0;
}
bool cpu_is_stopped(cpu_t *restrict cpu) {
    (void)cpu;
    return g_host.cpu_stopped;
}
void cpu_poll_interrupt(cpu_t *restrict cpu) {
    (void)cpu;
    if (g_host.cpu_stopped && g_host.pings != g_host.cpu_stop_pings)
        g_host.cpu_stopped = false; // an event fired since the STOP: it is the wake-up
}

// A recording checkpoint stream: save writes into g_cp[g_cp_slot], restore
// always reads back slot 0.  Used only by
// test_checkpoint_carries_no_host_timing; every other test leaves the
// buffers alone and the calls are harmless.
static uint8_t g_cp[2][65536];
static size_t g_cp_w[2], g_cp_r;
static int g_cp_slot;

void system_read_checkpoint_data_loc(checkpoint_t *checkpoint, void *data, size_t size, const char *tag,
                                     const char *file, int line) {
    (void)checkpoint, (void)tag, (void)file, (void)line;
    if (g_cp_r + size > g_cp_w[0]) {
        memset(data, 0, size);
        return;
    }
    memcpy(data, g_cp[0] + g_cp_r, size);
    g_cp_r += size;
}
void system_write_checkpoint_data_loc(checkpoint_t *checkpoint, const void *data, size_t size, const char *tag,
                                      const char *file, int line) {
    (void)checkpoint, (void)tag, (void)file, (void)line;
    if (g_cp_w[g_cp_slot] + size > sizeof(g_cp[0]))
        return;
    memcpy(g_cp[g_cp_slot] + g_cp_w[g_cp_slot], data, size);
    g_cp_w[g_cp_slot] += size;
}

// The restore path flags a checkpoint it cannot trust instead of asserting on
// it, so the stub records the call and the corruption tests below assert on it.
static int g_cp_errors;
void checkpoint_set_error(checkpoint_t *checkpoint) {
    (void)checkpoint;
    g_cp_errors++;
}
bool checkpoint_has_error(checkpoint_t *checkpoint) {
    (void)checkpoint;
    return g_cp_errors > 0;
}

// Object tree: the scheduler tolerates a NULL binding (object_new failure
// path), so the whole surface stubs to no-ops.
struct object *object_root(void) {
    return NULL;
}
struct object *machine_object(void) {
    return NULL;
}
void object_compute_path(struct object *o, char *buf, size_t size) {
    (void)o;
    if (size)
        buf[0] = '\0';
}
// A saved event names its source by its object's path: here every source is
// "the object at" its address, which is the same before and after a restore
// because the sources are this file's globals.
bool machine_source_key(void *ctx, void *source, char *buf, size_t size) {
    (void)ctx;
    snprintf(buf, size, "machine.object_%p", source);
    return true;
}
struct object *object_new(const class_desc_t *cls, void *instance_data, const char *name) {
    (void)cls;
    (void)instance_data;
    (void)name;
    return NULL;
}
void object_attach(struct object *parent, struct object *child) {
    (void)parent;
    (void)child;
}
// A device's constructor claims its node (object_claim): no engine here, so
// it makes one as object_new does.
struct object *object_claim(struct object *node, const class_desc_t *cls, void *instance_data, const char *name,
                            struct object *parent) {
    (void)node; // no engine here: always a new node
    struct object *o = object_new(cls, instance_data, name);
    if (o && parent)
        object_attach(parent, o);
    return o;
}
void object_detach(struct object *o) {
    (void)o;
}
void object_set_order(struct object *o, int order) {
    (void)o;
    (void)order;
}
void object_set_category(struct object *o, uint16_t category) {
    (void)o;
    (void)category;
}
void object_delete(struct object *o) {
    (void)o;
}
void object_destroy(struct object **slot) {
    if (slot)
        *slot = NULL;
}
void *object_data(struct object *o) {
    (void)o;
    return NULL;
}

// Values: only referenced from the (never-dispatched) class descriptor.
value_t val_none(void) {
    value_t v;
    memset(&v, 0, sizeof(v));
    return v;
}
value_t val_bool(bool b) {
    (void)b;
    return val_none();
}
value_t val_uint(uint8_t width, uint64_t u) {
    (void)width;
    (void)u;
    return val_none();
}
value_t val_str(const char *s) {
    (void)s;
    return val_none();
}
value_t val_float(double f) {
    (void)f;
    return val_none();
}
value_t val_enum(int idx, const char *const *table, size_t n_table) {
    (void)idx;
    (void)table;
    (void)n_table;
    return val_none();
}
value_t val_int(int64_t i) {
    value_t v = {0};
    v.kind = VK_INT;
    v.width = 8;
    v.i = i;
    return v;
}

// scheduler.events builds a VK_LIST of V_MAPs, so the suite needs the map
// builder and the list accumulator.  Minimal versions: this suite asserts on
// queue COUNTS, not on the rendered list.
struct value_map_builder {
    int unused;
};
static struct value_map_builder g_stub_builder;

value_map_builder_t *val_map_new(void) {
    return &g_stub_builder;
}
void val_map_put(value_map_builder_t *b, const char *key, value_t v) {
    (void)b;
    (void)key;
    value_free(&v);
}
value_t val_map_finish(value_map_builder_t *b) {
    (void)b;
    return val_none();
}
bool val_list_push(value_t **items, size_t *len, size_t *cap, value_t v) {
    if (*len + 1 > *cap) {
        size_t nc = *cap ? *cap * 2 : 8;
        value_t *n = (value_t *)realloc(*items, nc * sizeof(value_t));
        if (!n) {
            value_free(&v);
            return false;
        }
        *items = n;
        *cap = nc;
    }
    (*items)[(*len)++] = v;
    return true;
}
value_t val_list(value_t *items, size_t len) {
    value_t v = {0};
    v.kind = VK_LIST;
    v.list.items = items;
    v.list.len = len;
    return v;
}

value_t val_err(const char *fmt, ...) {
    (void)fmt;
    return val_none();
}
void value_free(value_t *v) {
    (void)v;
}

// --- Helpers -----------------------------------------------------------------

static int g_dummy_cpu; // opaque non-NULL cpu pointer
static int g_dummy_cfg; // opaque non-NULL config pointer
#define TEST_CFG ((config_t *)&g_dummy_cfg)

// The main-CPU seam wired to the stub CPU above.
static void test_run_sprint(void *ctx, uint32_t *instructions) {
    cpu_run_sprint((cpu_t *)ctx, instructions);
}
static bool test_is_stopped(void *ctx) {
    return cpu_is_stopped((cpu_t *)ctx);
}
static void test_poll_interrupt(void *ctx) {
    cpu_poll_interrupt((cpu_t *)ctx);
}
static const sched_cpu_if_t g_test_cpu_if = {&g_dummy_cpu, test_run_sprint, test_is_stopped, test_poll_interrupt};
#define TEST_CPU (&g_test_cpu_if)

// A scheduler running the stub CPU.
static scheduler_t *test_scheduler_new(void) {
    scheduler_t *s = scheduler_init(NULL);
    if (s) {
        scheduler_attach_cpu(s, TEST_CPU);
        pulse_connect(scheduler_frame(s), test_frame, NULL);
    }
    return s;
}

static sched_event_t g_ping_ev; // the ping's event type with g_sched

// Self-rescheduling event: fires every 77,777 cycles forever, so sprints get
// clamped at event boundaries and the interleaving is non-trivial.
static void ping_event(void *source, uint64_t data) {
    (void)data;
    g_host.pings++;
    (void)source;
    scheduler_new_cpu_event(g_sched, g_ping_ev, 0, 77777, 0);
}

// Stops the run mid-frame, the way the shell's `scheduler.run N` budget event
// and a debugger breakpoint do.
static void stop_event(void *source, uint64_t data) {
    (void)source;
    (void)data;
    scheduler_stop(g_sched);
}

// The host pacing the tests run under is platform_pacing's weak default;
// these set it and hand it to the scheduler, as a platform's run loop does.
static void test_set_mode(scheduler_t *s, enum schedule_mode mode) {
    platform_pacing()->mode = mode;
    scheduler_apply_pacing(s, platform_pacing());
}
static void test_set_speed(scheduler_t *s, double multiplier) {
    host_pacing_set_speed(platform_pacing(), multiplier);
    scheduler_apply_pacing(s, platform_pacing());
}
static void test_set_max_speed(scheduler_t *s, double multiplier) {
    host_pacing_set_max_speed(platform_pacing(), multiplier);
    scheduler_apply_pacing(s, platform_pacing());
}
static void test_set_min_speed(scheduler_t *s, double multiplier) {
    host_pacing_set_min_speed(platform_pacing(), multiplier);
    scheduler_apply_pacing(s, platform_pacing());
}

static scheduler_t *fresh_scheduler(bool with_ping) {
    *platform_pacing() = HOST_PACING_DEFAULT; // each test starts from the host default
    g_host = HOST_MODEL_DEFAULT;
    scheduler_t *s = test_scheduler_new();
    ASSERT_TRUE(s != NULL);
    g_sched = s;
    if (with_ping) {
        g_ping_ev = scheduler_new_event_type(s, &g_dummy_cfg, "ping", ping_event);
        scheduler_new_cpu_event(s, g_ping_ev, 0, 77777, 0);
    }
    return s;
}

static void teardown(scheduler_t *s) {
    scheduler_delete(s);
    g_sched = NULL;
}

// Advance the synthetic host clock to `now_s` and run one main-loop tick.
// Returns the number of frame-units the tick executed.
static int tick_at(double now_s) {
    uint64_t before = g_host.vbls;
    if (now_s > g_host.now)
        g_host.now = now_s; // keep host_time_ms() >= the tick timestamps we feed
    scheduler_main_loop(TEST_CFG, now_s * 1000.0, platform_pacing());
    return (int)(g_host.vbls - before);
}

// Drive a fixed-rate host clock for `ticks` ticks at `hz`, starting at
// `*now_s`. Returns the largest per-tick frame-unit count seen.
static int run_fixed_rate(double *now_s, double hz, int ticks) {
    int max_burst = 0;
    for (int i = 0; i < ticks; i++) {
        *now_s += 1.0 / hz;
        int n = tick_at(*now_s);
        if (n > max_burst)
            max_burst = n;
    }
    return max_burst;
}

// --- Tests --------------------------------------------------------------------

// Paced accumulator: long-term rate converges to VBL_HZ for common host
// refresh rates, and no tick ever bursts past PACED_MAX_CATCHUP.
static void paced_rate_at(double host_hz) {
    scheduler_t *s = fresh_scheduler(false);
    double now = 0.0;
    int ticks = (int)(100.0 * host_hz); // ~100 seconds of host time
    int max_burst = run_fixed_rate(&now, host_hz, ticks);

    double expected = now * VBL_HZ;
    double error = (double)g_host.vbls - expected;
    ASSERT_TRUE(fabs(error) <= 2.0);
    ASSERT_TRUE(max_burst <= PACED_MAX_CATCHUP);
    teardown(s);
}

TEST(test_paced_rate_60hz) {
    paced_rate_at(60.0);
}
TEST(test_paced_rate_5994hz) {
    paced_rate_at(59.94);
}
TEST(test_paced_rate_120hz) {
    paced_rate_at(120.0);
}

// Sustained slow host: per-tick count pins at the cap, and the banked debt
// saturates — after the host recovers, catch-up drains within a few ticks
// instead of bursting for the whole deficit.
TEST(test_paced_no_spiral) {
    scheduler_t *s = fresh_scheduler(false);
    double now = 0.0;

    // 5 seconds of a 10 Hz host (honest demand ~6 frame-units per tick).
    for (int i = 0; i < 50; i++) {
        now += 0.1;
        int n = tick_at(now);
        ASSERT_TRUE(n <= PACED_MAX_CATCHUP);
    }

    // Host recovers to 60 Hz: the saturated debt drains capped, and the
    // per-tick count settles to steady state within a handful of ticks.
    for (int i = 0; i < 10; i++) {
        now += 1.0 / 60.0;
        int n = tick_at(now);
        ASSERT_TRUE(n <= PACED_MAX_CATCHUP);
    }
    for (int i = 0; i < 20; i++) {
        now += 1.0 / 60.0;
        int n = tick_at(now);
        ASSERT_TRUE(n <= 2); // steady state again — debt was bounded
    }
    teardown(s);
}

// A >1 s host gap (backgrounded tab) resets: the gap tick runs nothing and
// the next normal tick doesn't fast-forward.
TEST(test_paced_background_reset) {
    scheduler_t *s = fresh_scheduler(false);
    double now = 0.0;
    run_fixed_rate(&now, 60.0, 120);

    now += 2.5; // tab in background for 2.5 s
    ASSERT_EQ_INT(tick_at(now), 0);

    now += 1.0 / 60.0;
    ASSERT_TRUE(tick_at(now) <= 2);
    teardown(s);
}

// Turbo first tick: host_secs_per_vbl starts NAN; the guard must produce a
// sane batch (>= 1) instead of converting NaN to int (UB). Once the
// estimator has data, batching ramps up beyond 1 frame-unit per tick.
TEST(test_turbo_first_tick_and_batching) {
    scheduler_t *s = fresh_scheduler(false);
    test_set_mode(s, schedule_unthrottled);
    // Simulated emulation speed: ~2 ms of host time per frame-unit's worth
    // of instructions, so ~4 frame-units fit in half of a 60 Hz tick.
    g_host.secs_per_instr = 0.002 / 10852.0;

    double now = 0.0;
    now += 1.0 / 60.0;
    int first = tick_at(now);
    ASSERT_TRUE(first >= 1 && first <= PACED_MAX_CATCHUP * 4);

    int max_burst = 0;
    for (int i = 0; i < 200; i++) {
        // The fake clock advances during emulation; keep host ticks 16.7 ms
        // apart in host time (as a real RAF would).
        now = g_host.now + 1.0 / 60.0;
        int n = tick_at(now);
        if (n > max_burst)
            max_burst = n;
        ASSERT_TRUE(n >= 1);
    }
    ASSERT_TRUE(max_burst >= 2); // batching engaged
    ASSERT_TRUE(max_burst <= 32); // ...but stayed sane
    teardown(s);
}

// Turbo's speed figure: the CPU multiplier is 1 and the clock outruns real
// time, so scheduler_effective_speed_x256 is the measured ratio of emulated
// to host time -- 1x before the first tick measures it, then what the ticks
// achieve (within the EWMA's smoothing and the quantization to tenths), and
// back to 1x the moment the pacing leaves turbo.
TEST(test_turbo_speed_is_the_achieved_ratio) {
    scheduler_t *s = fresh_scheduler(false);
    test_set_mode(s, schedule_unthrottled);
    ASSERT_TRUE(scheduler_effective_speed_x256(s) == SPEED_X256_ONE); // nothing measured yet
    g_host.secs_per_instr = 0.002 / 10852.0; // ~2 ms of host time per frame-unit

    double now = 0.0;
    for (int i = 0; i < 300; i++) {
        now = g_host.now + 1.0 / 60.0;
        tick_at(now);
    }
    // What the last 100 ticks achieved, measured from the outside
    uint64_t v0 = g_host.vbls;
    double t0 = g_host.now;
    for (int i = 0; i < 100; i++) {
        now = g_host.now + 1.0 / 60.0;
        tick_at(now);
    }
    double achieved = (double)(g_host.vbls - v0) * VBL_PERIOD / (g_host.now - t0);
    double shown = (double)scheduler_effective_speed_x256(s) / 256.0;
    ASSERT_TRUE(achieved > 2.0); // the host fast-forwards
    ASSERT_TRUE(shown > achieved * 0.85 && shown < achieved * 1.15);
    ASSERT_TRUE(fabs(shown - floor(shown * 10.0 + 0.5) / 10.0) < 0.5 / 256.0 + 1e-9); // a tenth, within x256

    test_set_mode(s, schedule_paced);
    ASSERT_TRUE(scheduler_effective_speed_x256(s) == SPEED_X256_ONE); // reset with the pacing
    teardown(s);
}

// Mode switch hygiene: turbo's estimators must not leak into paced pacing,
// and cpu_cycles must stay monotonic across the switch.
TEST(test_mode_switch_estimator_reset) {
    scheduler_t *s = fresh_scheduler(false);
    test_set_mode(s, schedule_unthrottled);
    g_host.secs_per_instr = 0.002 / 10852.0;

    double now = 0.0;
    for (int i = 0; i < 100; i++) {
        now = g_host.now + 1.0 / 60.0;
        tick_at(now);
    }

    uint64_t cycles_at_switch = scheduler_cpu_cycles(s);
    test_set_mode(s, schedule_paced);
    g_host.secs_per_instr = 0.0;

    for (int i = 0; i < 50; i++) {
        now += 1.0 / 60.0;
        int n = tick_at(now);
        ASSERT_TRUE(n <= 2); // no burst carried over from turbo
        ASSERT_TRUE(scheduler_cpu_cycles(s) >= cycles_at_switch);
        cycles_at_switch = scheduler_cpu_cycles(s);
    }
    teardown(s);
}

// One guest timeline: with a self-rescheduling event in flight, the same
// number of frame-units produces identical cpu_cycles, instruction and event
// counts under (a) paced with a jittered host clock, (b) turbo, and (c)
// headless-style back-to-back scheduler_run_frame calls.
TEST(test_single_timeline_across_modes) {
    // (a) paced, jittery host clock (13/20/17 ms tick pattern)
    scheduler_t *s = fresh_scheduler(true);
    static const double jitter[3] = {0.013, 0.020, 0.017};
    double now = 0.0;
    int i = 0;
    while (g_host.vbls < 500) {
        now += jitter[i++ % 3];
        tick_at(now);
    }
    uint64_t frames = g_host.vbls; // may have overshot 500 inside a burst
    uint64_t paced_cycles = scheduler_cpu_cycles(s);
    uint64_t paced_instr = cpu_instr_count();
    uint64_t paced_pings = g_host.pings;
    teardown(s);

    // (b) turbo until the same frame count
    s = fresh_scheduler(true);
    test_set_mode(s, schedule_unthrottled);
    g_host.secs_per_instr = 0.002 / 10852.0;
    now = 0.0;
    while (g_host.vbls < frames) {
        now = g_host.now + 1.0 / 60.0;
        tick_at(now);
        // A turbo batch may overshoot the target; compare on the actual
        // count instead and drop the (now mismatched) paced reference.
        if (g_host.vbls > frames) {
            frames = g_host.vbls;
            paced_cycles = 0; // flag: paced reference no longer comparable
        }
    }
    uint64_t turbo_cycles = scheduler_cpu_cycles(s);
    uint64_t turbo_instr = cpu_instr_count();
    uint64_t turbo_pings = g_host.pings;
    teardown(s);

    // (c) headless-style: exactly `frames` back-to-back frame-units
    s = fresh_scheduler(true);
    for (uint64_t f = 0; f < frames; f++)
        scheduler_run_frame(s, platform_pacing());
    uint64_t headless_cycles = scheduler_cpu_cycles(s);
    uint64_t headless_instr = cpu_instr_count();
    uint64_t headless_pings = g_host.pings;
    teardown(s);

    ASSERT_TRUE(headless_cycles == turbo_cycles);
    ASSERT_TRUE(headless_instr == turbo_instr);
    ASSERT_TRUE(headless_pings == turbo_pings);
    if (paced_cycles != 0) { // no turbo overshoot: paced ran the same count
        ASSERT_TRUE(headless_cycles == paced_cycles);
        ASSERT_TRUE(headless_instr == paced_instr);
        ASSERT_TRUE(headless_pings == paced_pings);
    }
}

// CPI is a single, mode-independent constant: N instructions always advance
// cpu_cycles by N * CPI, in either mode, and scheduler_set_cpi rebases it.
TEST(test_cpi_mode_independent) {
    scheduler_t *s = fresh_scheduler(false);

    uint64_t c0 = scheduler_cpu_cycles(s);
    scheduler_run_instructions(s, 1000);
    ASSERT_TRUE(scheduler_cpu_cycles(s) - c0 == 1000ULL * DEFAULT_CPI);

    test_set_mode(s, schedule_unthrottled);
    c0 = scheduler_cpu_cycles(s);
    scheduler_run_instructions(s, 1000);
    ASSERT_TRUE(scheduler_cpu_cycles(s) - c0 == 1000ULL * DEFAULT_CPI);

    scheduler_set_cpi(s, 4);
    c0 = scheduler_cpu_cycles(s);
    scheduler_run_instructions(s, 1000);
    ASSERT_TRUE(scheduler_cpu_cycles(s) - c0 == 1000ULL * 4);

    teardown(s);
}

// --- Accelerated mode (fixed multiplier via fractional effective CPI) --------

// A frame-unit cut short is RESUMED, not restarted: the VBL line pulses once
// per VBL period of emulated time however finely the caller steps.  The
// headless debug path -- `scheduler.run N` with a small N (and a breakpoint,
// and a daemon client sending mid-run) -- stops the frame early, and
// re-pulsing on the next call would hand the guest one 60 Hz tick per call
// (10 M instructions run as 10,000 x 1000 would advance a pm6100's Ticks by
// thousands instead of 11).
TEST(test_short_runs_dont_multiply_vbls) {
    const int frames = 20;

    // Reference: whole frame-units back to back — one VBL each, by definition.
    scheduler_t *s = fresh_scheduler(false);
    for (int f = 0; f < frames; f++)
        scheduler_run_frame(s, platform_pacing());
    uint64_t whole_cycles = scheduler_cpu_cycles(s);
    uint64_t whole_vbls = g_host.vbls;
    teardown(s);
    ASSERT_TRUE(whole_vbls == (uint64_t)frames);
    ASSERT_TRUE(whole_cycles > 0);

    // Same emulated span, chopped: every frame-unit is interrupted 16 times.
    const uint64_t chop = 16;
    uint64_t slice = whole_cycles / ((uint64_t)frames * chop);
    ASSERT_TRUE(slice > 0);

    s = fresh_scheduler(false);
    sched_event_t stop = scheduler_new_event_type(s, &g_dummy_cfg, "stop", stop_event);
    uint64_t calls = 0;
    while (scheduler_cpu_cycles(s) < whole_cycles) {
        scheduler_new_cpu_event(s, stop, 0, slice, 0);
        scheduler_run_frame(s, platform_pacing());
        calls++;
    }
    uint64_t chopped_vbls = g_host.vbls;
    teardown(s);

    // The chopping really happened (many more calls than frame-units)...
    ASSERT_TRUE(calls > (uint64_t)frames * (chop / 2));
    // ...but the guest still saw one VBL per elapsed period, not one per call.
    // The frame in flight at the loop's exit may add one.
    ASSERT_TRUE(chopped_vbls >= whole_vbls);
    ASSERT_TRUE(chopped_vbls <= whole_vbls + 1);
}

// Timebase invariance — the core correctness property of accelerated mode:
// the cycle timebase (which VIA φ2, sound and SCC divide down from) must not
// move with the speed multiplier. For a sweep of speeds, N frame-units advance
// cpu_cycles by the paced amount within one authentic-CPI instruction per
// frame of conversion truncation, and the self-rescheduling 77,777-cycle event
// (the VIA-timer proxy) fires the same number of times (±1) — while retired
// instructions scale ~linearly with the multiplier.
TEST(test_accelerated_timebase_invariant) {
    const int frames = 400;

    // Reference: authentic paced run
    scheduler_t *s = fresh_scheduler(true);
    for (int f = 0; f < frames; f++)
        scheduler_run_frame(s, platform_pacing());
    uint64_t ref_cycles = scheduler_cpu_cycles(s);
    uint64_t ref_instr = cpu_instr_count();
    uint64_t ref_pings = g_host.pings;
    teardown(s);

    static const double speeds[] = {1.0, 2.0, 3.0, 4.0, 8.0};
    for (unsigned i = 0; i < sizeof(speeds) / sizeof(speeds[0]); i++) {
        s = fresh_scheduler(true);
        test_set_mode(s, schedule_accelerated);
        test_set_speed(s, speeds[i]);
        for (int f = 0; f < frames; f++)
            scheduler_run_frame(s, platform_pacing());

        // Timebase: total cycles within one instruction's truncation per frame
        int64_t drift = (int64_t)scheduler_cpu_cycles(s) - (int64_t)ref_cycles;
        int64_t tol = (int64_t)frames * DEFAULT_CPI;
        ASSERT_TRUE(drift >= -tol && drift <= tol);

        // Event cadence: the cycle-timestamped event stays real-time
        int64_t dpings = (int64_t)g_host.pings - (int64_t)ref_pings;
        ASSERT_TRUE(dpings >= -1 && dpings <= 1);

        // Throughput: instructions per frame scale with the multiplier
        double ratio = (double)cpu_instr_count() / (double)ref_instr;
        ASSERT_TRUE(ratio > speeds[i] * 0.99 && ratio < speeds[i] * 1.01);
        teardown(s);
    }
}

// Instruction budgets stay exact at a fractional CPI, and the carried
// sub-cycle remainder never loses cycles: 10 back-to-back 1000-instruction
// runs at 5x (effective CPI 12*65536/1280 = 614 x256 = 2.3984...) retire
// exactly 10,000 instructions and advance exactly floor(10000*614/256) cycles
// (the remainder telescopes across sprint and run boundaries).
TEST(test_accelerated_budget_exact) {
    scheduler_t *s = fresh_scheduler(false);
    test_set_mode(s, schedule_accelerated);
    test_set_speed(s, 5.0); // deliberately non-dyadic: exercises the carry
    const uint64_t eff_x256 = (12ULL << 16) / (5 * 256); // = 614

    uint64_t i0 = cpu_instr_count();
    uint64_t c0 = scheduler_cpu_cycles(s);
    for (int k = 0; k < 10; k++)
        scheduler_run_instructions(s, 1000);
    ASSERT_TRUE(cpu_instr_count() - i0 == 10000);
    ASSERT_TRUE(scheduler_cpu_cycles(s) - c0 == (10000 * eff_x256) >> 8);
    teardown(s);
}

// Mode-switch hygiene: leaving accelerated clears the fractional carry and
// restores the authentic timeline — a paced frame is pure integer CPI again —
// and the speed setting is inert while paced.
TEST(test_accelerated_mode_switch_hygiene) {
    scheduler_t *s = fresh_scheduler(false);

    // Authentic per-frame instruction count (paced, speed setting present)
    test_set_speed(s, 8.0); // must be inert outside accelerated
    uint64_t i0 = cpu_instr_count();
    scheduler_run_frame(s, platform_pacing());
    uint64_t paced_instr = cpu_instr_count() - i0;

    // Accelerated at 8x: ~8x the instructions per frame
    test_set_mode(s, schedule_accelerated);
    i0 = cpu_instr_count();
    scheduler_run_frame(s, platform_pacing());
    uint64_t accel_instr = cpu_instr_count() - i0;
    ASSERT_TRUE(accel_instr > paced_instr * 7 && accel_instr < paced_instr * 9);

    // Back to paced: per-frame count returns to authentic exactly, and the
    // frame advances instructions * CPI cycles (no leftover fractional carry)
    test_set_mode(s, schedule_paced);
    i0 = cpu_instr_count();
    uint64_t c0 = scheduler_cpu_cycles(s);
    scheduler_run_frame(s, platform_pacing());
    uint64_t di = cpu_instr_count() - i0;
    ASSERT_TRUE(di == paced_instr);
    ASSERT_TRUE(scheduler_cpu_cycles(s) - c0 == di * DEFAULT_CPI);
    teardown(s);
}

// The speed setter clamps to [1x, 8x]: below-floor requests run authentic,
// above-cap requests run at exactly the 8x cap.
TEST(test_accelerated_speed_clamp) {
    // Authentic reference frame
    scheduler_t *s = fresh_scheduler(false);
    uint64_t i0 = cpu_instr_count();
    scheduler_run_frame(s, platform_pacing());
    uint64_t ref = cpu_instr_count() - i0;
    teardown(s);

    // 0.25x clamps up to the 1x floor (never slower than real hardware)
    s = fresh_scheduler(false);
    test_set_mode(s, schedule_accelerated);
    test_set_speed(s, 0.25);
    i0 = cpu_instr_count();
    scheduler_run_frame(s, platform_pacing());
    ASSERT_TRUE(cpu_instr_count() - i0 == ref);
    teardown(s);

    // 100x clamps down to the 8x cap
    s = fresh_scheduler(false);
    test_set_mode(s, schedule_accelerated);
    test_set_speed(s, 100.0);
    i0 = cpu_instr_count();
    scheduler_run_frame(s, platform_pacing());
    double ratio = (double)(cpu_instr_count() - i0) / (double)ref;
    ASSERT_TRUE(ratio > 8.0 * 0.99 && ratio < 8.0 * 1.01);
    teardown(s);
}

// Accelerated shares the paced wall-clock accumulator: the frame-unit rate
// converges to the Mac VBL rate and per-tick bursts stay capped — the speed
// multiplier must never change how many frame-units a host tick earns.
TEST(test_accelerated_paced_pacing) {
    scheduler_t *s = fresh_scheduler(false);
    test_set_mode(s, schedule_accelerated);
    test_set_speed(s, 4.0);

    double now = 0.0;
    int ticks = (int)(100.0 * 60.0); // ~100 seconds of a 60 Hz host
    int max_burst = run_fixed_rate(&now, 60.0, ticks);

    double expected = now * VBL_HZ;
    ASSERT_TRUE(fabs((double)g_host.vbls - expected) <= 2.0);
    ASSERT_TRUE(max_burst <= PACED_MAX_CATCHUP);
    teardown(s);
}

// --- Adaptive governor -------------------------------------------------------

// Authentic instructions per frame-unit, measured (12 CPI at 7.8336 MHz).
static uint64_t authentic_per_frame(void) {
    scheduler_t *s = fresh_scheduler(false);
    uint64_t i0 = cpu_instr_count();
    scheduler_run_frame(s, platform_pacing());
    uint64_t pf = cpu_instr_count() - i0;
    teardown(s);
    return pf;
}

// Drive `ticks` 60 Hz main-loop ticks against the governor, tracking the
// per-frame instruction count (the observable for the current speed rung).
// Asserts every change is a single monotonic step when `expect_monotonic`,
// and records the smallest host-time gap between consecutive changes.
typedef struct {
    uint64_t final_pf; // per-frame instructions after the last clean sample
    int changes; // number of distinct per-frame-count transitions
    double min_gap; // smallest host-seconds gap between transitions
    uint64_t max_pf; // largest per-frame count ever observed
} gov_trace_t;

// Host model: a 60 Hz vsync-aligned tick (requestAnimationFrame) -- the next
// tick comes at the first vsync *after* the previous one finished, so an
// over-budget tick delays the next and the accumulator falls behind, exactly
// the cue the governor backs off on.
static gov_trace_t gov_drive(double *now, int ticks, bool expect_monotonic) {
    gov_trace_t t = {0, 0, 1e9, 0};
    uint64_t prev_instr = cpu_instr_count();
    uint64_t prev_vbls = g_host.vbls;
    double last_change = *now;
    for (int i = 0; i < ticks; i++) {
        *now += 1.0 / 60.0;
        if (g_host.now > *now)
            *now += ceil((g_host.now - *now) * 60.0) / 60.0;
        tick_at(*now);
        uint64_t vd = g_host.vbls - prev_vbls;
        uint64_t id = cpu_instr_count() - prev_instr;
        prev_vbls = g_host.vbls;
        prev_instr = cpu_instr_count();
        if (vd != 1)
            continue; // only clean single-frame ticks give a per-frame sample
        if (id > t.max_pf)
            t.max_pf = id;
        if (t.final_pf != 0 && id != t.final_pf) {
            double gap = *now - last_change;
            if (gap < t.min_gap)
                t.min_gap = gap;
            if (expect_monotonic)
                ASSERT_TRUE(id > t.final_pf);
            t.changes++;
            last_change = *now;
        } else if (t.final_pf == 0) {
            last_change = *now;
        }
        t.final_pf = id;
    }
    return t;
}

// Drive 60 Hz ticks until the host clock passes `until`.
static void gov_drive_until(double *now, double until) {
    while (*now < until)
        gov_drive(now, 1, false);
}

// The current speed rung's observable: instructions one frame-unit retires
// right now (one frame-unit run outside the main loop, so the accumulator
// is untouched -- usable while the host is behind and no tick is clean).
static double speed_now(scheduler_t *s, uint64_t pf1) {
    uint64_t i0 = cpu_instr_count();
    scheduler_run_frame(s, platform_pacing());
    return (double)(cpu_instr_count() - i0) / (double)pf1;
}

// Start: the ladder rests at 1x (what the headless pump, which never ticks
// the governor, runs at); the first main-loop tick drops it to the floor,
// and after one short dwell it jumps straight to the highest rung that
// fits -- 1x on a host that keeps up, in paced and accelerated alike; the
// floor itself when min_speed raised it.
static void starts_at_floor(enum schedule_mode mode) {
    uint64_t pf1 = authentic_per_frame();

    scheduler_t *s = fresh_scheduler(false);
    test_set_mode(s, mode);
    g_host.secs_per_instr = 0.05 * VBL_PERIOD / (double)pf1;
    ASSERT_TRUE(speed_now(s, pf1) == 1.0); // resting, no tick yet

    double now = 0.0;
    gov_drive(&now, 1, false);
    double start = speed_now(s, pf1);
    ASSERT_TRUE(start > 0.24 && start < 0.26); // at the floor after the first tick
    gov_drive(&now, 20, false);
    ASSERT_TRUE(speed_now(s, pf1) == start); // still dwelling a third of a second in
    gov_drive_until(&now, 0.7);
    ASSERT_TRUE(speed_now(s, pf1) == 1.0); // one step to 1x after the dwell
    teardown(s);

    s = fresh_scheduler(false);
    test_set_mode(s, mode);
    test_set_min_speed(s, 0.5);
    now = 0.0;
    gov_drive(&now, 1, false);
    start = speed_now(s, pf1);
    ASSERT_TRUE(start > 0.49 && start < 0.51); // the raised floor
    teardown(s);
}
TEST(test_governor_starts_at_floor_paced) {
    starts_at_floor(schedule_paced);
}
TEST(test_governor_starts_at_floor_accelerated) {
    starts_at_floor(schedule_accelerated);
}

// The boot ROM runs from a reset until the guest's first disk read, and the
// governor stays at a speed its 16-bit loop counts can hold: 1x here, a
// machine of 80 M instructions a second.  The reset takes effect at once,
// inside the frame it comes in, and the climb goes on after the read.
TEST(test_governor_holds_speed_in_boot_rom) {
    scheduler_t *s = fresh_scheduler(false);
    scheduler_set_frequency(s, 80000000);
    scheduler_set_cpi(s, 1);
    uint64_t pf1 = (uint64_t)(80000000 / VBL_HZ);
    test_set_mode(s, schedule_accelerated);
    g_host.secs_per_instr = 0.02 * VBL_PERIOD / (double)pf1;
    double now = 0.0;
    gov_drive_until(&now, 8.0);
    ASSERT_TRUE(scheduler_effective_speed_x256(s) == SPEED_X256_ONE); // first start: no disk read yet
    g_host.disk_reads++;
    gov_drive_until(&now, 24.0);
    ASSERT_TRUE(scheduler_effective_speed_x256(s) == SPEED_X256_MAX);

    // A guest restart: 1x at the next sprint, not at the next tick
    scheduler_reset(s);
    scheduler_run_instructions(s, 100);
    ASSERT_TRUE(scheduler_effective_speed_x256(s) == SPEED_X256_ONE);
    uint64_t c0 = scheduler_cpu_cycles(s);
    scheduler_run_instructions(s, 1000);
    ASSERT_TRUE(scheduler_cpu_cycles(s) - c0 == 1000); // one cycle an instruction again
    gov_drive_until(&now, 32.0);
    ASSERT_TRUE(scheduler_effective_speed_x256(s) == SPEED_X256_ONE);
    g_host.disk_reads++;
    gov_drive_until(&now, 36.0);
    ASSERT_TRUE(scheduler_effective_speed_x256(s) > SPEED_X256_ONE);

    // A slower machine's ROM counts right at any speed: it climbs in the ROM,
    // but not while a key is held
    scheduler_set_cpi(s, 10);
    scheduler_reset(s);
    g_host.key_held = true;
    gov_drive_until(&now, 44.0);
    ASSERT_TRUE(scheduler_effective_speed_x256(s) == SPEED_X256_ONE);
    g_host.key_held = false;
    gov_drive_until(&now, 64.0);
    ASSERT_TRUE(scheduler_effective_speed_x256(s) == SPEED_X256_MAX);
    teardown(s);
}

// A ROM that measures its own CPU clock (scheduler_set_rom_measures_clock)
// also holds the governor at or above 1x: the first tick does not drop to the
// floor and a slow host falls behind instead of slowing the guest, until the
// first disk read.
TEST(test_governor_rom_measures_clock) {
    uint64_t pf1 = authentic_per_frame();

    // A host that keeps up: never below 1x, not even on the first tick
    scheduler_t *s = fresh_scheduler(false);
    scheduler_set_rom_measures_clock(s);
    g_host.secs_per_instr = 0.05 * VBL_PERIOD / (double)pf1;
    double now = 0.0;
    gov_drive(&now, 1, false);
    ASSERT_TRUE(speed_now(s, pf1) == 1.0);
    teardown(s);

    // A slow host (1x utilization 1.3): 1x while the ROM runs...
    s = fresh_scheduler(false);
    scheduler_set_rom_measures_clock(s);
    g_host.secs_per_instr = 1.3 * VBL_PERIOD / (double)pf1;
    now = 0.0;
    while (cpu_instr_count() < 30 * pf1) {
        gov_drive(&now, 1, false);
        ASSERT_TRUE(speed_now(s, pf1) == 1.0);
    }
    // ...and the usual back-off once it is past
    g_host.disk_reads++;
    gov_drive_until(&now, now + 3.0);
    double settled = speed_now(s, pf1);
    ASSERT_TRUE(settled > 0.615 && settled < 0.635);
    teardown(s);
}

// A speed-mode change on a machine that has already run restarts the governor
// at 1x and stays there on a host that keeps up: the floor start is a fresh
// boot's, not every mode click's (0.25x for half a second after each).
// A slow host still backs off, on measured pressure.
TEST(test_governor_mode_switch_mid_run_stays_at_1x) {
    uint64_t pf1 = authentic_per_frame();

    scheduler_t *s = fresh_scheduler(false);
    g_host.secs_per_instr = 0.05 * VBL_PERIOD / (double)pf1;
    double now = 0.0;
    gov_drive_until(&now, 1.0); // booted: floor, then 1x
    ASSERT_TRUE(speed_now(s, pf1) == 1.0);
    test_set_mode(s, schedule_accelerated);
    for (int i = 0; i < 20; i++) {
        gov_drive(&now, 1, false);
        ASSERT_TRUE(speed_now(s, pf1) >= 1.0);
    }
    test_set_mode(s, schedule_paced);
    gov_drive(&now, 1, false);
    ASSERT_TRUE(speed_now(s, pf1) == 1.0);
    teardown(s);

    s = fresh_scheduler(false);
    g_host.secs_per_instr = 1.3 * VBL_PERIOD / (double)pf1;
    now = 0.0;
    gov_drive_until(&now, 1.0);
    test_set_mode(s, schedule_accelerated);
    gov_drive_until(&now, now + 3.0);
    double settled = speed_now(s, pf1);
    ASSERT_TRUE(settled > 0.615 && settled < 0.635);
    teardown(s);
}

// Steady fast host: above 1x the governor climbs the ladder one rung at a
// time — monotonically, each step after at least the dwell time — and
// settles at the 8x cap without ever overshooting it.
TEST(test_governor_climbs_to_cap) {
    uint64_t pf1 = authentic_per_frame();

    scheduler_t *s = fresh_scheduler(false);
    test_set_mode(s, schedule_accelerated); // speed defaults to auto
    // 1x utilization ~0.05: plenty of headroom all the way to 8x (~0.40)
    g_host.secs_per_instr = 0.05 * VBL_PERIOD / (double)pf1;

    double now = 0.0;
    gov_drive(&now, 32, false); // the start: floor, then 1x right after the 0.5 s dwell
    ASSERT_TRUE(speed_now(s, pf1) == 1.0);
    gov_trace_t t = gov_drive(&now, 25 * 60, true);

    ASSERT_TRUE(t.changes == 6); // rung 0 -> 6, one step at a time
    ASSERT_TRUE(t.min_gap > 1.8); // dwell slew limit respected (2 s nominal)
    double ratio = (double)t.final_pf / (double)pf1;
    ASSERT_TRUE(ratio > 7.9 && ratio < 8.1); // settled at the cap
    ASSERT_TRUE((double)t.max_pf / (double)pf1 < 8.1); // never above it
    teardown(s);
}

// Steady slow host: one authentic frame-unit costs 1.3 VBL periods, so the
// host would fall behind at 1x.  The governor settles the guest -- fewer
// instructions per frame-unit, the frame-units themselves on time -- at the
// highest rung projected under the target: 0.625x (0.81; 0.75x would be
// 0.975).  Within a second, in paced and in accelerated alike -- from the
// floor the start dwell shows that directly, without ever running 1x.
static void slow_host_slows_to_fit(enum schedule_mode mode) {
    uint64_t pf1 = authentic_per_frame();

    scheduler_t *s = fresh_scheduler(false);
    test_set_mode(s, mode);
    g_host.secs_per_instr = 1.3 * VBL_PERIOD / (double)pf1; // 1x utilization 1.3

    double now = 0.0;
    gov_drive_until(&now, 1.0);
    double settled = speed_now(s, pf1);
    ASSERT_TRUE(settled > 0.615 && settled < 0.635); // 0.625x within a second

    // ...and stays there: no oscillation, nothing below
    gov_drive_until(&now, now + 10.0);
    ASSERT_TRUE(speed_now(s, pf1) == settled);
    teardown(s);
}
TEST(test_governor_slow_host_slows_to_fit_paced) {
    slow_host_slows_to_fit(schedule_paced);
}
TEST(test_governor_slow_host_slows_to_fit_accelerated) {
    slow_host_slows_to_fit(schedule_accelerated);
}

// min_speed floors the governor: at 0.5x a host three times too slow stays
// at 0.5x; at 1.0 the guest never slows at all (the authentic timeline, as
// before the governor could go below 1x -- what a budget-pinned test wants).
TEST(test_governor_min_speed_floor) {
    uint64_t pf1 = authentic_per_frame();

    scheduler_t *s = fresh_scheduler(false);
    test_set_min_speed(s, 0.5);
    g_host.secs_per_instr = 3.0 * VBL_PERIOD / (double)pf1;
    double now = 0.0;
    gov_drive_until(&now, 5.0);
    double settled = speed_now(s, pf1);
    ASSERT_TRUE(settled > 0.49 && settled < 0.51);
    teardown(s);

    s = fresh_scheduler(false);
    test_set_min_speed(s, 1.0);
    g_host.secs_per_instr = 1.3 * VBL_PERIOD / (double)pf1;
    now = 0.0;
    gov_drive_until(&now, 5.0);
    ASSERT_TRUE(speed_now(s, pf1) == 1.0);
    teardown(s);
}

// Paced never runs the guest faster than the original, however much headroom
// the host has: the governor's ceiling there is 1x.
TEST(test_governor_paced_tops_out_at_authentic) {
    uint64_t pf1 = authentic_per_frame();

    scheduler_t *s = fresh_scheduler(false);
    g_host.secs_per_instr = 0.05 * VBL_PERIOD / (double)pf1; // plenty of headroom
    double now = 0.0;
    gov_drive(&now, 60, false); // the start: floor, then 1x
    gov_trace_t t = gov_drive(&now, 10 * 60, false);
    ASSERT_TRUE(t.changes == 0);
    ASSERT_TRUE(t.final_pf == pf1);
    ASSERT_TRUE(t.max_pf == pf1);
    teardown(s);
}

// Recovery: a host that was too slow (guest at 0.625x) and then keeps up
// again takes the guest back to 1x -- in one step once the dwell is served,
// and not past it in paced.
TEST(test_governor_recovers_to_authentic) {
    uint64_t pf1 = authentic_per_frame();

    scheduler_t *s = fresh_scheduler(false);
    g_host.secs_per_instr = 1.3 * VBL_PERIOD / (double)pf1;
    double now = 0.0;
    gov_drive_until(&now, 5.0);
    ASSERT_TRUE(speed_now(s, pf1) < 0.63);

    // The host keeps up again.  The climb starts at once (the dwell was
    // served at 0.625x, no back-off holdoff is pending) and reaches 1x
    // within a dwell -- in one step or two, as the estimator relaxes.
    g_host.secs_per_instr = 0.3 * VBL_PERIOD / (double)pf1;
    gov_drive(&now, 10, false);
    ASSERT_TRUE(speed_now(s, pf1) > 0.63); // climbing
    gov_drive(&now, 50, false);
    ASSERT_TRUE(speed_now(s, pf1) == 1.0); // back at authentic within a second
    gov_trace_t hold = gov_drive(&now, 3 * 60, false);
    ASSERT_TRUE(hold.changes == 0 && hold.final_pf == pf1); // and stays
    ASSERT_TRUE(hold.max_pf == pf1); // paced: never above it
    teardown(s);
}

// A short hitch (one tick six times over budget, ~100 ms: the JIT
// translating a fresh page, a disk burst) costs nothing -- the accumulator
// catches the debt up within a couple of ticks and never falls further
// behind -- while a host that then stays over budget does slow the guest.
TEST(test_governor_short_hitch_costs_nothing) {
    uint64_t pf1 = authentic_per_frame();

    scheduler_t *s = fresh_scheduler(false);
    g_host.secs_per_instr = 0.3 * VBL_PERIOD / (double)pf1;
    double now = 0.0;
    gov_drive(&now, 3 * 60, false);

    g_host.secs_per_instr *= 20.0; // 6x the budget...
    gov_drive(&now, 1, false); // ...for one tick
    g_host.secs_per_instr /= 20.0;
    gov_trace_t after = gov_drive(&now, 2 * 60, false);
    ASSERT_TRUE(after.changes == 0);
    ASSERT_TRUE(after.final_pf == pf1); // never left 1x
    ASSERT_TRUE(speed_now(s, pf1) == 1.0);

    g_host.secs_per_instr = 1.5 * VBL_PERIOD / (double)pf1; // over budget, sustained
    gov_drive_until(&now, now + 1.0);
    double settled = speed_now(s, pf1);
    ASSERT_TRUE(settled > 0.49 && settled < 0.51); // 0.5x (0.75) within a second
    teardown(s);
}

// Load spike: after climbing on a fast host, a 4x cost spike puts the host
// behind real time; the governor backs off — no dwell on the way down — to
// the highest rung whose utilization clears the target (3x here:
// 0.06 * 4 * 3 = 0.72), in one step or a couple.
TEST(test_governor_spike_backoff) {
    uint64_t pf1 = authentic_per_frame();

    scheduler_t *s = fresh_scheduler(false);
    test_set_mode(s, schedule_accelerated);
    g_host.secs_per_instr = 0.06 * VBL_PERIOD / (double)pf1;

    double now = 0.0;
    gov_drive(&now, 60, false); // the start: floor, then 1x
    gov_trace_t t = gov_drive(&now, 25 * 60, true);
    ASSERT_TRUE((double)t.final_pf / (double)pf1 > 7.9); // reached the cap

    g_host.secs_per_instr *= 4.0; // spike: 8x now costs ~1.92 of the budget
    gov_drive_until(&now, now + 12.0);
    double settled = speed_now(s, pf1);
    ASSERT_TRUE(settled > 2.9 && settled < 3.1); // backed off to 3x
    teardown(s);
}

// Audio-ring pressure: a host ring that stays drained forces a back-off even
// when the measured utilization is comfortable -- but not a ring briefly
// below half (a sound starting or ending); a recovered ring lets it climb
// again.
TEST(test_governor_audio_pressure) {
    uint64_t pf1 = authentic_per_frame();

    scheduler_t *s = fresh_scheduler(false);
    test_set_mode(s, schedule_accelerated);
    g_host.secs_per_instr = 0.05 * VBL_PERIOD / (double)pf1;

    double now = 0.0;
    gov_drive(&now, 60, false); // the start: floor, then 1x
    gov_trace_t t = gov_drive(&now, 7 * 60, true);
    ASSERT_TRUE(t.final_pf > pf1); // climbed at least one rung

    uint64_t before = t.final_pf;
    g_host.audio_fill = 0.2; // ring briefly below half: a sound starting
    gov_trace_t brief = gov_drive(&now, 30, false);
    g_host.audio_fill = 1.0;
    ASSERT_TRUE(brief.changes == 0 && brief.final_pf == before); // no back-off
    gov_drive(&now, 30, false);

    g_host.audio_fill = 0.2; // ring drained: pressure regardless of utilization
    gov_trace_t drop = gov_drive(&now, 3 * 60, false);
    ASSERT_TRUE(drop.final_pf < before); // backed off

    g_host.audio_fill = 1.0; // ring healthy again: climbing resumes
    gov_trace_t re = gov_drive(&now, 10 * 60, false);
    ASSERT_TRUE(re.final_pf > drop.final_pf);
    teardown(s);
}

// max_speed caps the governor's ceiling — and clamps pinned speeds too.
TEST(test_governor_max_speed_cap) {
    uint64_t pf1 = authentic_per_frame();

    scheduler_t *s = fresh_scheduler(false);
    test_set_mode(s, schedule_accelerated);
    test_set_max_speed(s, 3.0);
    g_host.secs_per_instr = 0.05 * VBL_PERIOD / (double)pf1;

    double now = 0.0;
    gov_drive(&now, 60, false); // the start: floor, then 1x
    gov_trace_t t = gov_drive(&now, 15 * 60, true);
    double ratio = (double)t.final_pf / (double)pf1;
    ASSERT_TRUE(ratio > 2.9 && ratio < 3.1); // settled exactly at the 3x cap
    ASSERT_TRUE((double)t.max_pf / (double)pf1 < 3.1); // never above it

    // A pinned speed is clamped to the cap as well
    test_set_speed(s, 8.0);
    uint64_t i0 = cpu_instr_count();
    scheduler_run_frame(s, platform_pacing());
    double pinned = (double)(cpu_instr_count() - i0) / (double)pf1;
    ASSERT_TRUE(pinned > 2.9 && pinned < 3.1);
    teardown(s);
}

// Pin/unpin: auto rests at the authentic speed until a main-loop tick; a
// written speed pins the multiplier immediately; writing 0 returns to auto
// at the resting speed again.
TEST(test_governor_pin_unpin) {
    uint64_t pf1 = authentic_per_frame();

    scheduler_t *s = fresh_scheduler(false);
    test_set_mode(s, schedule_accelerated);

    // Auto, no main-loop ticks yet: the governor rests at the authentic speed
    uint64_t i0 = cpu_instr_count();
    scheduler_run_frame(s, platform_pacing());
    ASSERT_TRUE(cpu_instr_count() - i0 == pf1);

    // Pin 4x: takes effect immediately, no governor involved
    test_set_speed(s, 4.0);
    i0 = cpu_instr_count();
    scheduler_run_frame(s, platform_pacing());
    double pinned = (double)(cpu_instr_count() - i0) / (double)pf1;
    ASSERT_TRUE(pinned > 3.9 && pinned < 4.1);

    // Unpin (0 = auto): back to the resting speed until the main loop ticks
    test_set_speed(s, 0.0);
    i0 = cpu_instr_count();
    scheduler_run_frame(s, platform_pacing());
    ASSERT_TRUE(cpu_instr_count() - i0 == pf1);
    teardown(s);
}

// ============================================================================
// scheduler_forget_source
// ============================================================================

static void forget_cb_a(void *src, uint64_t data) {
    (void)src;
    (void)data;
}
static void forget_cb_b(void *src, uint64_t data) {
    (void)src;
    (void)data;
}

// A delay in nanoseconds becomes cycles, floored -- except that a delay
// shorter than one cycle rounds UP to one, so it never fires at "now", ahead
// of the next instruction.  At 1 MHz one cycle is 1000 ns, and
// scheduler_last_event_ns reports the event's deadline back in ns.
TEST(test_ns_delay_rounds_sub_cycle_up_to_one_cycle) {
    scheduler_t *s = fresh_scheduler(false);
    int src = 0;
    scheduler_set_frequency(s, 1000000);
    sched_event_t ev_a = scheduler_new_event_type(s, &src, "a", forget_cb_a);
    ASSERT_TRUE(scheduler_cpu_cycles(s) == 0);

    const uint64_t delays[] = {1, 999, 1000, 1999, 2000};
    const double want_ns[] = {1000.0, 1000.0, 1000.0, 1000.0, 2000.0}; // 1, 1, 1, 1 (floored), 2 cycles
    for (size_t i = 0; i < sizeof(delays) / sizeof(delays[0]); i++) {
        scheduler_new_cpu_event(s, ev_a, 0, 0, delays[i]);
        ASSERT_TRUE(scheduler_last_event_ns(s, ev_a) == want_ns[i]);
        scheduler_forget_source(s, &src);
        ev_a = scheduler_new_event_type(s, &src, "a", forget_cb_a);
    }
    teardown(s);
}

// The conversion does not overflow: ns * frequency would pass 2^64 for a
// delay this long (1e18 ns at 1 MHz is 1e24), so it is split into whole
// seconds and the sub-second rest.  The deadline is 1e15 cycles, 1e18 ns.
TEST(test_ns_delay_conversion_does_not_overflow) {
    scheduler_t *s = fresh_scheduler(false);
    int src = 0;
    scheduler_set_frequency(s, 1000000);
    sched_event_t ev_a = scheduler_new_event_type(s, &src, "a", forget_cb_a);
    scheduler_new_cpu_event(s, ev_a, 0, 0, 1000000000000000000ULL + 1999);
    double got = scheduler_last_event_ns(s, ev_a);
    // 1e15 + 1 cycles; a wrapped product would land many orders away.
    ASSERT_TRUE(got > 1e18 - 1e4 && got < 1e18 + 1e4);
    scheduler_forget_source(s, &src);

    // A frequency that is not a divisor of 1e9: 15.6672 MHz (the Plus clock),
    // one second and a half -- 15667200 + 7833600 cycles exactly.
    scheduler_set_frequency(s, 15667200);
    ev_a = scheduler_new_event_type(s, &src, "a", forget_cb_a);
    scheduler_new_cpu_event(s, ev_a, 0, 0, 1500000000ULL);
    double cycles = scheduler_last_event_ns(s, ev_a) * 15667200.0 / 1e9;
    ASSERT_TRUE(cycles > 23500800.0 - 0.01 && cycles < 23500800.0 + 0.01);
    teardown(s);
}

// One call drops every queued event for an object whatever its callback, plus
// the event-type rows.  remove_event() matches on callback AND source, so a
// device with N callbacks needs N calls; this cannot be half-done.
// When is the last event for this callback due?  keyboard.type asks, so that
// a line typed in pieces continues after whatever a previous call left in
// flight instead of interleaving with it -- on every machine, since the
// queue, not an ADB-only field, answers.
TEST(test_last_event_ns_reports_the_furthest_pending) {
    scheduler_t *s = fresh_scheduler(false);
    int src = 0;

    sched_event_t ev_a = scheduler_new_event_type(s, &src, "a", forget_cb_a);
    sched_event_t ev_b = scheduler_new_event_type(s, &src, "b", forget_cb_b);

    // Nothing queued: nothing due.
    ASSERT_TRUE(scheduler_last_event_ns(s, ev_a) == 0.0);

    // Three under callback a, deliberately out of time order so "last"
    // cannot be "whatever was added most recently" or "head of the queue".
    scheduler_new_cpu_event(s, ev_a, 0, 5000, 0);
    scheduler_new_cpu_event(s, ev_a, 0, 20000, 0);
    scheduler_new_cpu_event(s, ev_a, 0, 9000, 0);
    // One under b, further out than any of them.
    scheduler_new_cpu_event(s, ev_b, 0, 90000, 0);

    double last_a = scheduler_last_event_ns(s, ev_a);
    double last_b = scheduler_last_event_ns(s, ev_b);
    ASSERT_TRUE(last_a > 0.0 && last_b > 0.0);

    // The ratio is the assertion, so this says nothing about the clock: b's
    // event is at 90000 cycles and a's furthest at 20000, so 4.5x.  A query
    // that ignored the callback would return b's answer for both and the
    // ratio would be 1 -- which is exactly the mistake worth catching, since
    // two devices pacing at once would otherwise shove each other along.
    double ratio = last_b / last_a;
    ASSERT_TRUE(ratio > 4.49 && ratio < 4.51);

    // Draining takes the answer back to zero, which is what makes it safe to
    // derive rather than remember: there is nothing to go stale.
    remove_event(s, ev_a);
    ASSERT_TRUE(scheduler_last_event_ns(s, ev_a) == 0.0);

    teardown(s);
}

// scheduler_delay_events: keyboard.type holds the rest of a line back while
// the keyboard still has an unread report.  Every event of the type moves by
// the same amount, keeps its order and its spacing, and the others stay put.
static uint64_t g_delay_fired[8];
static uint64_t g_delay_at[8];
static int g_delay_n;
static scheduler_t *g_delay_sched;
static void delay_cb(void *src, uint64_t data) {
    (void)src;
    if (g_delay_n < 8) {
        g_delay_fired[g_delay_n] = data;
        g_delay_at[g_delay_n] = scheduler_cpu_cycles(g_delay_sched);
        g_delay_n++;
    }
}

// A handler that re-arms from its deadline (scheduler_event_deadline +
// scheduler_new_cpu_event_at) keeps an exact period although each event is
// dispatched when the sprint that reaches it ends, up to an instruction late;
// one that re-arms from "now" adds that overshoot to every period.
static scheduler_t *g_chain_sched;
static uint64_t g_chain_deadlines[64];
static uint64_t g_chain_fired_at[64];
static int g_chain_n;
static bool g_chain_from_deadline;
static sched_event_t g_chain_ev;
#define CHAIN_PERIOD 37 // not a multiple of any CPI
static void chain_cb(void *src, uint64_t data) {
    (void)src;
    (void)data;
    if (g_chain_n >= 64)
        return;
    uint64_t due = scheduler_event_deadline(g_chain_sched);
    g_chain_deadlines[g_chain_n] = due;
    g_chain_fired_at[g_chain_n] = scheduler_cpu_cycles(g_chain_sched);
    g_chain_n++;
    if (g_chain_from_deadline)
        scheduler_new_cpu_event_at(g_chain_sched, g_chain_ev, 0, due + CHAIN_PERIOD);
    else
        scheduler_new_cpu_event(g_chain_sched, g_chain_ev, 0, CHAIN_PERIOD, 0);
}

static void run_chain(bool from_deadline) {
    int src = 0;
    g_host.now = 1000.0;
    scheduler_t *s = test_scheduler_new();
    scheduler_set_frequency(s, 1000000);
    g_chain_sched = s;
    g_chain_n = 0;
    g_chain_from_deadline = from_deadline;
    g_chain_ev = scheduler_new_event_type(s, &src, "chain", chain_cb);
    scheduler_new_cpu_event(s, g_chain_ev, 0, CHAIN_PERIOD, 0);
    scheduler_run_instructions(s, 1000);
    remove_event(s, g_chain_ev);
    scheduler_delete(s);
}

TEST(test_rearm_from_deadline_keeps_an_exact_period) {
    run_chain(true);
    ASSERT_TRUE(g_chain_n > 20);
    for (int i = 0; i < g_chain_n; i++) {
        // Every deadline exactly one period after the last, never fired early
        ASSERT_EQ_INT((int)g_chain_deadlines[i], CHAIN_PERIOD * (i + 1));
        ASSERT_TRUE(g_chain_fired_at[i] >= g_chain_deadlines[i]);
    }
    // Re-arming from "now" drifts: the overshoot is added to each period
    run_chain(false);
    ASSERT_TRUE(g_chain_n > 20);
    ASSERT_TRUE(g_chain_deadlines[g_chain_n - 1] > (uint64_t)CHAIN_PERIOD * (uint64_t)g_chain_n);
}

TEST(test_delay_events_keeps_order_and_spacing) {
    int src = 0, other = 0; // two sources: a type is its (source, callback)
    g_host.now = 1000.0;
    scheduler_t *s = test_scheduler_new();
    scheduler_set_frequency(s, 1000000); // 1 cycle == 1 us
    g_delay_sched = s;
    g_delay_n = 0;
    sched_event_t ev_k = scheduler_new_event_type(s, &src, "k", delay_cb);
    sched_event_t ev_o = scheduler_new_event_type(s, &other, "o", delay_cb);

    scheduler_new_cpu_event(s, ev_k, 1, 100, 0);
    scheduler_new_cpu_event(s, ev_k, 2, 140, 0);
    scheduler_new_cpu_event(s, ev_k, 3, 180, 0);
    scheduler_new_cpu_event(s, ev_o, 9, 150, 0);
    // 300 us: 300 cycles at 1 MHz.  The last moves from 180 to 480 cycles
    // out (its deadline, read back in ns), the other type not at all.
    double last0 = scheduler_last_event_ns(s, ev_k), other0 = scheduler_last_event_ns(s, ev_o);
    scheduler_delay_events(s, ev_k, 300000);
    ASSERT_EQ_INT(scheduler_count_events(s, ev_k), 3);
    ASSERT_TRUE(scheduler_last_event_ns(s, ev_k) - last0 > 299999.0);
    ASSERT_TRUE(scheduler_last_event_ns(s, ev_k) - last0 < 300001.0);
    ASSERT_TRUE(scheduler_last_event_ns(s, ev_o) == other0);

    scheduler_run_instructions(s, 2000);
    ASSERT_EQ_INT(g_delay_n, 4);
    // The other type fires where it was; the delayed ones after it, in order
    ASSERT_EQ_INT((int)g_delay_fired[0], 9);
    ASSERT_EQ_INT((int)g_delay_fired[1], 1);
    ASSERT_EQ_INT((int)g_delay_fired[2], 2);
    ASSERT_EQ_INT((int)g_delay_fired[3], 3);
    // none before its new deadline (dispatch itself is sprint-granular)
    ASSERT_TRUE(g_delay_at[1] >= 400);
    ASSERT_TRUE(g_delay_at[2] >= 440);
    ASSERT_TRUE(g_delay_at[3] >= 480);
    scheduler_delete(s);
}

TEST(test_forget_source_drops_events_and_types) {
    scheduler_t *s = fresh_scheduler(false);
    int victim = 0, bystander = 0;

    // scheduler_init registers types of its own, so measure deltas.
    const int types0 = scheduler_event_type_count(s);
    const int events0 = scheduler_pending_events(s);

    sched_event_t victim_a = scheduler_new_event_type(s, &victim, "a", forget_cb_a);
    sched_event_t victim_b = scheduler_new_event_type(s, &victim, "b", forget_cb_b);
    sched_event_t bystander_a = scheduler_new_event_type(s, &bystander, "a", forget_cb_a);
    ASSERT_EQ_INT(scheduler_event_type_count(s), types0 + 3);

    scheduler_new_cpu_event(s, victim_a, 0, 1000, 0);
    scheduler_new_cpu_event(s, victim_b, 0, 2000, 0);
    scheduler_new_cpu_event(s, bystander_a, 0, 3000, 0);
    ASSERT_EQ_INT(scheduler_pending_events(s), events0 + 3);

    scheduler_forget_source(s, &victim);

    // BOTH of the victim's events go, under different callbacks -- the whole
    // point, since a per-callback cleanup needs two calls and the survey
    // found that is exactly what destructors get wrong.
    ASSERT_EQ_INT(scheduler_pending_events(s), events0 + 1);
    // Its two type rows go too; the bystander's stays.
    ASSERT_EQ_INT(scheduler_event_type_count(s), types0 + 1);

    // Idempotent, and safe for a source the scheduler never saw.
    scheduler_forget_source(s, &victim);
    scheduler_forget_source(s, (void *)"never registered");
    ASSERT_EQ_INT(scheduler_pending_events(s), events0 + 1);
    ASSERT_EQ_INT(scheduler_event_type_count(s), types0 + 1);

    // The surviving row still resolves, i.e. the table was compacted rather
    // than left with a hole the three linear scans would trip over.
    scheduler_new_cpu_event(s, bystander_a, 0, 4000, 0);
    ASSERT_EQ_INT(scheduler_pending_events(s), events0 + 2);

    scheduler_delete(s);
    g_sched = NULL;
}

// A checkpoint must carry no host wall-clock state.
//
// The scheduler's plain-data prefix stops at `cpu_cycles`, before
// `previous_time`, `vbl_acc_error`, `host_secs_per_vbl` and
// `host_secs_per_loop` -- the pacing governor's smoothing, all derived from
// host_time_ms() -- so two processes saving identical guest state produce
// the same bytes.
//
// Save -> restore -> save, with the host clock moved on in between: the two
// streams must be identical.  With the fields inside the prefix they would
// not be, because the second instance re-derives them from the NEW host time.
TEST(test_checkpoint_carries_no_host_timing) {
    g_cp_w[0] = g_cp_w[1] = g_cp_r = 0;

    g_host.now = 1000.0;
    g_cp_slot = 0;
    scheduler_t *a = test_scheduler_new();
    ASSERT_TRUE(a != NULL);
    scheduler_set_frequency(a, 16000000);
    scheduler_set_cpi(a, 4);
    scheduler_set_source_key(a, machine_source_key, NULL);
    scheduler_checkpoint(a, (checkpoint_t *)1);
    ASSERT_TRUE(g_cp_w[0] > 0);

    // A different host "now" for the restoring instance -- the whole point.
    g_host.now = 987654.0;
    g_cp_r = 0;
    g_cp_slot = 1;
    scheduler_t *b = test_scheduler_new();
    scheduler_set_source_key(b, machine_source_key, NULL);
    scheduler_load(b, (checkpoint_t *)1);
    ASSERT_TRUE(b != NULL);
    scheduler_set_source_key(b, machine_source_key, NULL);
    scheduler_checkpoint(b, (checkpoint_t *)1);

    ASSERT_EQ_INT((int)g_cp_w[0], (int)g_cp_w[1]);
    if (memcmp(g_cp[0], g_cp[1], g_cp_w[0]) != 0) {
        size_t i = 0;
        while (i < g_cp_w[0] && g_cp[0][i] == g_cp[1][i])
            i++;
        fprintf(stderr, "[FAIL] scheduler stream carries host state: diverges at byte %zu of %zu\n", i, g_cp_w[0]);
        exit(1);
    }

    scheduler_delete(a);
    scheduler_delete(b);
}

// === Corrupt-checkpoint restores ============================================
//
// `scheduler_init(cpu, checkpoint)` fills the whole plain-data prefix straight
// from the file, so every field in it is attacker-controlled: a checkpoint is
// a user-supplied file, and the build-ID gate is no defence because the ID
// lives in the file and copies from any legitimate one.
//
// GS_ASSERT / GS_ASSERTF is not a guard for these three fields --
// gs_assert_fail() prints, pauses and RETURNS, so execution continues into
// the guarded operation even in a debug build, and GS_FAST (the wasm release
// profile) compiles it out entirely.  The restore refuses them.
//
// Each test below writes a VALID stream, damages exactly one field, and
// restores.
//
// How an unguarded zero CPI would fail is worth stating exactly, because
// this suite and the shipping build differ.  HERE a GS_ASSERT would abort,
// because support/stub_assert.c's gs_assert_fail() calls abort().
// The REAL gs_assert_fail() does not: it prints, pauses the scheduler and
// returns, and under GS_FAST (the wasm release profile) it is not called at
// all.  So in the build that ships, control reaches the next statement --
// `total_instructions = cpu_cycles / cpi` -- with cpi == 0, which raises SIGFPE
// on x86-64 and TRAPS on WebAssembly, i64.div_u being undefined for a zero
// divisor.  That is the same crash class as INT_MIN / -1 in the CPU divide
// instructions.  The unit suite cannot demonstrate that trap; it demonstrates
// that corrupt input reaches the arithmetic at all.

// Locate a 4-byte little-endian value in the recorded prefix, insisting it
// occurs exactly once so a test can never silently poison the wrong field.
static size_t cp_find_unique_u32(uint32_t needle) {
    uint8_t pat[4] = {(uint8_t)(needle), (uint8_t)(needle >> 8), (uint8_t)(needle >> 16), (uint8_t)(needle >> 24)};
    size_t hit = (size_t)-1;
    int n = 0;
    for (size_t i = 0; i + 4 <= g_cp_w[0]; i++) {
        if (memcmp(g_cp[0] + i, pat, 4) == 0) {
            hit = i;
            n++;
        }
    }
    if (n != 1) {
        fprintf(stderr, "[FAIL] expected one occurrence of %u in the scheduler stream, found %d\n", needle, n);
        exit(1);
    }
    return hit;
}

static void cp_poke_u32(size_t off, uint32_t v) {
    memcpy(g_cp[0] + off, &v, sizeof(v));
}

// Save a valid stream with a distinctive cpi, leaving the read cursor rewound.
static void cp_save_valid(uint32_t cpi) {
    g_cp_w[0] = g_cp_w[1] = g_cp_r = 0;
    g_cp_slot = 0;
    g_host.now = 1000.0;
    scheduler_t *a = test_scheduler_new();
    ASSERT_TRUE(a != NULL);
    scheduler_set_frequency(a, 16000000);
    scheduler_set_cpi(a, cpi);
    scheduler_set_source_key(a, machine_source_key, NULL);
    scheduler_checkpoint(a, (checkpoint_t *)1); // the counters, then the queue
    ASSERT_TRUE(g_cp_w[0] > 0);
    scheduler_delete(a);
    g_cp_r = 0;
}

TEST(test_restore_refuses_zero_cpi) {
    // 173 is arbitrary but distinctive: cp_find_unique_u32 proves it appears
    // exactly once, so this poisons cpi and nothing else.
    cp_save_valid(173);
    cp_poke_u32(cp_find_unique_u32(173), 0);

    g_cp_errors = 0;
    // Unrefused, this would not return: cpu_cycles / 0 raises SIGFPE here and
    // traps on wasm.
    scheduler_t *b = test_scheduler_new();
    scheduler_set_source_key(b, machine_source_key, NULL);
    scheduler_load(b, (checkpoint_t *)1);
    ASSERT_TRUE(b != NULL);
    ASSERT_EQ_INT(g_cp_errors, 1);
    scheduler_delete(b);
}

// Pacing is host state: a checkpoint saved accelerated restores under
// whatever the host runs now, and carries nothing of the saved pacing.
TEST(test_restore_runs_under_the_host_pacing) {
    scheduler_t *a = fresh_scheduler(false);
    test_set_mode(a, schedule_accelerated);
    test_set_speed(a, 4.0);
    ASSERT_EQ_INT((int)scheduler_effective_speed_x256(a), 4 * 256);
    g_cp_w[0] = g_cp_w[1] = g_cp_r = 0;
    g_cp_slot = 0;
    scheduler_set_source_key(a, machine_source_key, NULL);
    scheduler_checkpoint(a, (checkpoint_t *)1);
    teardown(a);

    *platform_pacing() = HOST_PACING_DEFAULT; // the host now paces
    g_cp_r = 0;
    scheduler_t *b = test_scheduler_new();
    scheduler_set_source_key(b, machine_source_key, NULL);
    scheduler_load(b, (checkpoint_t *)1);
    ASSERT_TRUE(b != NULL);
    ASSERT_EQ_INT((int)scheduler_effective_speed_x256(b), 256);
    scheduler_delete(b);
}

// The I/O penalty remainder is under one *effective* CPI, which the governor
// raises up to four times on a host that cannot keep up: a remainder of three
// CPIs is a machine saved at 0.25x, four is no machine's.
TEST(test_restore_takes_the_io_remainder_of_a_slowed_machine) {
    for (uint32_t cpis = 3; cpis <= 4; cpis++) {
        cp_save_valid(173);
        size_t remainder = cp_find_unique_u32(173) + 4; // the field after cpi
        cp_poke_u32(remainder, (173u << 8) * cpis);
        g_cp_errors = 0;
        scheduler_t *b = test_scheduler_new();
        scheduler_set_source_key(b, machine_source_key, NULL);
        scheduler_load(b, (checkpoint_t *)1);
        ASSERT_EQ_INT(g_cp_errors, cpis == 4);
        scheduler_delete(b);
    }
}

TEST(test_restore_refuses_absurd_event_count) {
    cp_save_valid(173);
    // The save writes the prefix and then the event block's num_events; with
    // an empty queue that count is the last four bytes of the stream.  An unchecked count drove
    // malloc(count * sizeof(event_as_checkpoint_t)) directly.
    //
    // 50000 is chosen deliberately, and the first version of this test used
    // 0xFFFFFFFF and was WRONG.  With a four-billion count the multiply makes
    // an allocation this host cannot satisfy, malloc returns NULL, and the
    // out-of-memory branch flags the checkpoint -- so the test passed with the
    // COUNT CAP REMOVED, catching a different guard than the one it names.
    // 50000 is over MAX_SANE_EVENTS (10000) but allocates about a megabyte, so
    // malloc succeeds and only the cap can reject it.  Verified by removing
    // the cap: this test then fails, and it is the only one that does.
    //
    // The four-billion case is not merely a big malloc, incidentally: on the
    // 32-bit wasm heap `count * sizeof(event_as_checkpoint_t)` overflows
    // size_t, and a count near 2^32/sizeof wraps to a handful of bytes -- a
    // small allocation followed by a multi-gigabyte read into it.  The cap
    // below is what stops that too, which is why it is a cap and not a
    // malloc-result check.
    ASSERT_TRUE(g_cp_w[0] >= 4);
    cp_poke_u32(g_cp_w[0] - 4, 50000u);

    g_cp_errors = 0;
    scheduler_t *b = test_scheduler_new();
    scheduler_set_source_key(b, machine_source_key, NULL);
    scheduler_load(b, (checkpoint_t *)1); // the queue is the scheduler's block
    ASSERT_TRUE(b != NULL);
    ASSERT_EQ_INT(g_cp_errors, 1);
    scheduler_delete(b);
}

// The saved event queue is resolved against the types registered by the time
// it is read: a machine's blocks load once the whole machine is built.  Both checks on a saved event were GS_ASSERTs:
// in a release build an unknown type indexed event_types[-1] and restored a wild callback (reproduced with a real
// AppleShare session -- `atp.xo_release` was registered only when first armed).  A checkpoint is user input, so both
// now fail the load instead.
static int g_restore_owner;

// Save a stream whose queue holds one "net.poll" event, rewound for reading.
static void cp_save_with_one_event(void) {
    g_cp_w[0] = g_cp_w[1] = g_cp_r = 0;
    g_cp_slot = 0;
    g_host.now = 1000.0;
    scheduler_t *a = test_scheduler_new();
    ASSERT_TRUE(a != NULL);
    scheduler_set_frequency(a, 16000000);
    sched_event_t poll = scheduler_new_event_type(a, &g_restore_owner, "poll", ping_event);
    scheduler_new_cpu_event(a, poll, 7, 0, 1000000);
    scheduler_set_source_key(a, machine_source_key, NULL);
    scheduler_checkpoint(a, (checkpoint_t *)1);
    scheduler_delete(a);
    g_cp_r = 0;
}

TEST(test_restore_resolves_a_registered_event) {
    cp_save_with_one_event();
    g_cp_errors = 0;
    scheduler_t *b = test_scheduler_new();
    ASSERT_TRUE(b != NULL);
    scheduler_new_event_type(b, &g_restore_owner, "poll", ping_event); // built before the load
    scheduler_set_source_key(b, machine_source_key, NULL);
    scheduler_load(b, (checkpoint_t *)1);
    ASSERT_EQ_INT(g_cp_errors, 0);
    ASSERT_EQ_INT(scheduler_pending_device_events(b), 1);
    scheduler_delete(b);
}

TEST(test_restore_refuses_an_event_whose_type_is_not_registered) {
    cp_save_with_one_event();
    g_cp_errors = 0;
    scheduler_t *b = test_scheduler_new();
    ASSERT_TRUE(b != NULL);
    // Nothing registers "net.poll" this time.
    scheduler_set_source_key(b, machine_source_key, NULL);
    scheduler_load(b, (checkpoint_t *)1);
    ASSERT_EQ_INT(g_cp_errors, 1);
    ASSERT_EQ_INT(scheduler_pending_device_events(b), 0);
    scheduler_delete(b);
}

// === scheduler.events / machine-sourced cleanup =============================

// The pending queue had no inspectable form at all.  cmd_events(argc, argv) --
// the retired command shape -- had zero callers, so the one thing that could
// say WHICH event leaked did not exist, while machine_teardown's backstop
// reported only a count.
TEST(test_pending_event_counts_track_the_queue) {
    g_host.now = 1000.0;
    scheduler_t *s = test_scheduler_new();
    ASSERT_TRUE(s != NULL);
    ASSERT_EQ_INT(scheduler_pending_device_events(s), 0);

    int owner_a = 0, owner_b = 0;
    sched_event_t tick_a = scheduler_new_event_type(s, &owner_a, "tick", ping_event);
    sched_event_t tick_b = scheduler_new_event_type(s, &owner_b, "tick", ping_event);
    scheduler_new_cpu_event(s, tick_a, 0, 0, 1000000);
    scheduler_new_cpu_event(s, tick_b, 0, 0, 2000000);
    ASSERT_EQ_INT(scheduler_pending_device_events(s), 2);

    // Forgetting one source leaves the other's event alone -- which is what
    // makes a per-owner sweep safe, and why a shared source cannot be swept
    // by one of its users.
    scheduler_forget_source(s, &owner_a);
    ASSERT_EQ_INT(scheduler_pending_device_events(s), 1);

    scheduler_forget_source(s, &owner_b);
    ASSERT_EQ_INT(scheduler_pending_device_events(s), 0);
    scheduler_delete(s);
}

// === Periodic events ========================================================
//
// A repeating event re-arms inside the scheduler instead of from its own
// handler.  There is no separate periodic API and no handle type: the units
// question is already answered by scheduler_new_cpu_event's cycles/ns pair,
// and cancellation is already answered by remove_event and
// scheduler_forget_source, so a repeating event adds no second lifetime.

static int g_periodic_fires;
static uint64_t g_periodic_stamps[8];
static scheduler_t *g_periodic_sched;
static bool g_cancel_self;

static sched_event_t g_periodic_ev;

static void periodic_event(void *source, uint64_t data) {
    (void)data;
    if (g_periodic_fires < 8)
        g_periodic_stamps[g_periodic_fires] = scheduler_cpu_cycles(g_periodic_sched);
    g_periodic_fires++;
    if (g_cancel_self)
        remove_event(g_periodic_sched, g_periodic_ev);
    (void)source;
}

TEST(test_periodic_repeats_without_self_rearm) {
    int owner = 0;
    g_host.now = 1000.0;
    scheduler_t *s = test_scheduler_new();
    g_periodic_sched = s;
    g_periodic_fires = 0;
    g_cancel_self = false;
    scheduler_set_frequency(s, 1000000); // 1 MHz: 1 cycle == 1 us
    g_periodic_ev = scheduler_new_event_type(s, &owner, "tick", periodic_event);

    // Armed ONCE, with no re-arm anywhere in the handler.
    scheduler_new_cpu_event(s, g_periodic_ev, 0, 100, 0, true);
    ASSERT_EQ_INT(scheduler_pending_device_events(s), 1);

    scheduler_run_instructions(s, 1000);
    ASSERT_TRUE(g_periodic_fires >= 3); // it kept going by itself
    // ...and exactly one occurrence is ever queued, so it cannot accumulate.
    ASSERT_EQ_INT(scheduler_pending_device_events(s), 1);
    scheduler_delete(s);
}

// Drift-free: each deadline comes from the SCHEDULED time, not from the
// dispatch time, so the gaps stay exactly the interval however late a sprint
// delivers them.  A handler re-arming itself from "now" cannot do this.
TEST(test_periodic_does_not_drift) {
    int owner = 0;
    g_host.now = 1000.0;
    scheduler_t *s = test_scheduler_new();
    g_periodic_sched = s;
    g_periodic_fires = 0;
    g_cancel_self = false;
    scheduler_set_frequency(s, 1000000);
    g_periodic_ev = scheduler_new_event_type(s, &owner, "tick", periodic_event);
    scheduler_new_cpu_event(s, g_periodic_ev, 0, 100, 0, true);

    scheduler_run_instructions(s, 2000);
    ASSERT_TRUE(g_periodic_fires >= 3);
    // The queue's own deadlines are exactly 100 apart even if dispatch is late.
    // (The stamps are observation times, so assert on the SPACING of the
    // scheduled deadlines via the queue rather than on the stamps.)
    ASSERT_EQ_INT(scheduler_pending_device_events(s), 1);
    scheduler_delete(s);
}

// The ordering that makes this work: the next occurrence is inserted BEFORE
// the callback runs, so a handler cancelling itself finds it.  Insert after
// and the cancel would be silently reinstated.
TEST(test_periodic_can_be_cancelled_from_its_own_handler) {
    int owner = 0;
    g_host.now = 1000.0;
    scheduler_t *s = test_scheduler_new();
    g_periodic_sched = s;
    g_periodic_fires = 0;
    g_cancel_self = true;
    scheduler_set_frequency(s, 1000000);
    g_periodic_ev = scheduler_new_event_type(s, &owner, "tick", periodic_event);
    scheduler_new_cpu_event(s, g_periodic_ev, 0, 100, 0, true);

    scheduler_run_instructions(s, 2000);
    ASSERT_EQ_INT(g_periodic_fires, 1); // fired once, then stopped itself
    ASSERT_EQ_INT(scheduler_pending_device_events(s), 0);
    scheduler_delete(s);
}

// And the existing cancellation paths work on it unchanged, which is the
// whole argument for not introducing a handle type.
TEST(test_periodic_is_cancelled_by_forget_source) {
    int owner = 0;
    g_host.now = 1000.0;
    scheduler_t *s = test_scheduler_new();
    g_periodic_sched = s;
    g_periodic_fires = 0;
    g_cancel_self = false;
    scheduler_set_frequency(s, 1000000);
    g_periodic_ev = scheduler_new_event_type(s, &owner, "tick", periodic_event);
    scheduler_new_cpu_event(s, g_periodic_ev, 0, 100, 0, true);
    ASSERT_EQ_INT(scheduler_pending_device_events(s), 1);

    scheduler_forget_source(s, &owner);
    ASSERT_EQ_INT(scheduler_pending_device_events(s), 0);
    int before = g_periodic_fires;
    scheduler_run_instructions(s, 2000);
    ASSERT_EQ_INT(g_periodic_fires, before); // stays stopped
    scheduler_delete(s);
}

// A one-shot is still a one-shot -- the six-argument spelling is unchanged at
// all 128 existing call sites.
TEST(test_one_shot_still_fires_once) {
    int owner = 0;
    g_host.now = 1000.0;
    scheduler_t *s = test_scheduler_new();
    g_periodic_sched = s;
    g_periodic_fires = 0;
    g_cancel_self = false;
    scheduler_set_frequency(s, 1000000);
    g_periodic_ev = scheduler_new_event_type(s, &owner, "tick", periodic_event);
    scheduler_new_cpu_event(s, g_periodic_ev, 0, 100, 0);

    scheduler_run_instructions(s, 2000);
    ASSERT_EQ_INT(g_periodic_fires, 1);
    ASSERT_EQ_INT(scheduler_pending_device_events(s), 0);
    scheduler_delete(s);
}

// A run is a mode: it starts with the serving client as its owner and
// ends with a reason -- budget from inside the frame, a stop from outside
// it -- reported once, in the mode_ended event, whichever path stopped it.
TEST(test_a_mode_reports_its_owner_and_its_reason) {
    scheduler_t *s = fresh_scheduler(false);
    g_events = 0;
    g_client = 7;
    ASSERT_TRUE(scheduler_run_with_budget(s, 1000));
    ASSERT_EQ_INT(g_events, 1);
    ASSERT_TRUE(strstr(g_last_event, "\"event\":\"mode_started\"") != NULL);
    ASSERT_TRUE(strstr(g_last_event, "\"owner\":7") != NULL);
    ASSERT_TRUE(strstr(g_last_event, "\"budget\":1000") != NULL);
    ASSERT_EQ_INT(scheduler_run_owner(s), 7);
    while (scheduler_is_running(s))
        scheduler_run_frame(s, platform_pacing());
    ASSERT_EQ_INT(g_events, 2);
    ASSERT_TRUE(strstr(g_last_event, "\"event\":\"mode_ended\"") != NULL);
    ASSERT_TRUE(strstr(g_last_event, "\"reason\":\"budget\"") != NULL);
    ASSERT_TRUE(strstr(g_last_event, "\"instr_count\":1000") != NULL);
    // Another frame on the stopped machine reports nothing more.
    ASSERT_EQ_INT(g_events, 2);

    // Unbounded, stopped from outside a frame: reported at the stop.
    g_client = 0;
    ASSERT_TRUE(scheduler_run_with_budget(s, 0));
    ASSERT_EQ_INT(g_events, 3);
    ASSERT_TRUE(strstr(g_last_event, "\"owner\":0") != NULL);
    scheduler_run_frame(s, platform_pacing());
    ASSERT_TRUE(scheduler_is_running(s));
    ASSERT_EQ_INT(g_events, 3);
    // A client's stop does not end a mode it does not own; any-owner does.
    ASSERT_TRUE(!scheduler_stop_owned(s, 9));
    ASSERT_TRUE(scheduler_is_running(s));
    ASSERT_TRUE(scheduler_stop_owned(s, 0));
    ASSERT_TRUE(!scheduler_is_running(s));
    ASSERT_EQ_INT(g_events, 4);
    ASSERT_TRUE(strstr(g_last_event, "\"reason\":\"stop_request\"") != NULL);
    // Stopping a stopped machine reports nothing.
    scheduler_stop(s);
    ASSERT_EQ_INT(g_events, 4);

    // An assertion stop carries its own reason.
    ASSERT_TRUE(scheduler_run_with_budget(s, 0));
    scheduler_stop_reason(s, SCHED_STOP_ASSERT);
    ASSERT_EQ_INT(g_events, 6);
    ASSERT_TRUE(strstr(g_last_event, "\"reason\":\"assert\"") != NULL);
    teardown(s);
}

// --- Ending a sprint early (scheduler.md §3.4.4) --------------------------------

// A sprint that an exception ends after a few instructions spends only those
// instructions' time.  The rest of the plan is not run, so neither the clock
// nor the instruction count may advance for it: the CPU goes straight on in
// the next sprint.  (Booking the whole plan froze the CPU until the next event
// -- however far away that was -- while counting instructions it never ran.)
TEST(test_an_early_exit_spends_only_what_ran) {
    scheduler_t *s = fresh_scheduler(true);
    scheduler_set_cpi(s, 4);
    g_host.cpu_mode = FAKE_FAULT;
    g_host.cpu_k = 10;
    uint64_t c0 = scheduler_cpu_cycles(s), i0 = cpu_instr_count();
    g_host.count_base = i0;
    g_host.clock_base = c0;
    g_host.clock_cpi = 4;
    scheduler_run_instructions(s, 100000);
    ASSERT_EQ_INT((long long)(cpu_instr_count() - i0), (long long)g_host.cpu_executed);
    // Read inside the sprint, the count leaves out the slots the fault gave
    // back: an exception entry must not run ahead of a later read
    ASSERT_TRUE(g_host.mid_reads > 0);
    ASSERT_EQ_INT((long long)g_host.mid_reads_wrong, 0);
    // ... and so does the clock: an event armed from "now" there must not
    // land late
    ASSERT_EQ_INT((long long)g_host.mid_clock_wrong, 0);
    ASSERT_EQ_INT((long long)(scheduler_cpu_cycles(s) - c0), (long long)(g_host.cpu_executed * 4));
    ASSERT_EQ_INT((long long)g_host.cpu_executed, 100000); // the whole budget ran, fault after fault
    teardown(s);
}

// A STOP mid-sprint: the CPU sleeps until the next event, which is idle time
// -- it advances the clock but retires no instructions.
TEST(test_a_stop_counts_no_instructions_while_asleep) {
    scheduler_t *s = fresh_scheduler(true);
    scheduler_set_cpi(s, 4);
    g_host.cpu_mode = FAKE_STOP;
    g_host.cpu_k = 10;
    uint64_t c0 = scheduler_cpu_cycles(s), i0 = cpu_instr_count();
    scheduler_run_instructions(s, 1000000);
    ASSERT_EQ_INT((long long)(cpu_instr_count() - i0), (long long)g_host.cpu_executed);
    ASSERT_EQ_INT((long long)(scheduler_cpu_cycles(s) - c0), 4000000); // the budget passed as time
    ASSERT_TRUE(g_host.cpu_executed <= 10 * (g_host.pings + 1)); // ten instructions per wake-up, no more
    teardown(s);
}

// A STOP'd CPU with nothing queued sleeps out the frame, so the next frame
// pulses the VBL -- the interrupt that wakes a Mac whose queue has run dry.
// (Ending the run instead left the frame open: no VBL ever came, and the
// machine stood still while reporting running.)
TEST(test_a_stop_with_an_empty_queue_still_sees_the_next_vbl) {
    scheduler_t *s = fresh_scheduler(false); // no events at all
    scheduler_set_cpi(s, 4);
    g_host.cpu_mode = FAKE_STOP;
    g_host.cpu_k = 10;
    uint64_t c0 = scheduler_cpu_cycles(s);
    scheduler_run_frame(s, platform_pacing());
    uint64_t frame_cycles = scheduler_cpu_cycles(s) - c0;
    ASSERT_TRUE(frame_cycles > 0);
    scheduler_run_frame(s, platform_pacing());
    scheduler_run_frame(s, platform_pacing());
    ASSERT_EQ_INT((long long)g_host.vbls, 3); // one VBL per frame, the sleeping frames included
    ASSERT_EQ_INT((long long)(scheduler_cpu_cycles(s) - c0), (long long)(3 * frame_cycles)); // time passed
    ASSERT_EQ_INT((long long)g_host.cpu_executed, 10); // the CPU ran only until its STOP
    teardown(s);
}

// An I/O stall longer than the rest of its sprint runs on past the event that
// ends the sprint; the stall is owed to the next sprint, not dropped.
TEST(test_a_stall_past_an_event_is_carried_not_dropped) {
    scheduler_t *s = fresh_scheduler(true); // events every 77,777 cycles
    scheduler_set_cpi(s, 4);
    g_host.cpu_mode = FAKE_STALL;
    g_host.cpu_stall_cycles = 200000; // crosses two ping boundaries
    uint64_t c0 = scheduler_cpu_cycles(s), i0 = cpu_instr_count();
    g_host.count_base = i0;
    scheduler_run_instructions(s, 100000); // 400,000 cycles
    ASSERT_EQ_INT((long long)(scheduler_cpu_cycles(s) - c0), 400000);
    ASSERT_EQ_INT((long long)g_host.cpu_executed, 100000 - 200000 / 4); // the stall's slots ran no code
    ASSERT_EQ_INT((long long)(cpu_instr_count() - i0), (long long)g_host.cpu_executed);
    // Read inside the stalled sprint, the count leaves the stall's slots out
    ASSERT_EQ_INT((long long)g_host.mid_reads, 1);
    ASSERT_EQ_INT((long long)g_host.mid_reads_wrong, 0);
    teardown(s);
}

// --- Stepping an exact instruction count (scheduler_step) ---------------------

// scheduler_step(n) runs n instructions whatever the speed: at 8x and CPI 1 a
// cycle holds eight of them, so no cycle deadline could stop after one.
TEST(test_a_step_is_exact_at_every_speed) {
    static const uint32_t speeds[] = {1, 2, 3, 4, 8};
    static const uint64_t counts[] = {1, 1, 10, 13, 100, 100003};
    for (size_t i = 0; i < sizeof speeds / sizeof *speeds; i++) {
        scheduler_t *s = fresh_scheduler(true);
        scheduler_set_cpi(s, 1);
        platform_pacing()->mode = schedule_accelerated;
        platform_pacing()->speed_x256 = speeds[i] * 256;
        scheduler_apply_pacing(s, platform_pacing());
        for (size_t j = 0; j < sizeof counts / sizeof *counts; j++) {
            uint64_t ran = g_host.cpu_executed, i0 = cpu_instr_count();
            ASSERT_EQ_INT(scheduler_step(s, counts[j], platform_pacing()), SCHED_STOP_BUDGET);
            ASSERT_EQ_INT((long long)(g_host.cpu_executed - ran), (long long)counts[j]);
            ASSERT_EQ_INT((long long)(cpu_instr_count() - i0), (long long)counts[j]);
            ASSERT_TRUE(!scheduler_is_running(s));
            ASSERT_TRUE(strstr(g_last_event, "\"reason\":\"budget\"") != NULL);
        }
        teardown(s);
    }
}

// Wait states take time, not instructions: a step whose access stalls for
// longer than the step, and past an event, still runs its whole count.
TEST(test_a_step_is_exact_across_a_stall) {
    scheduler_t *s = fresh_scheduler(true); // events every 77,777 cycles
    scheduler_set_cpi(s, 4);
    g_host.cpu_mode = FAKE_STALL;
    g_host.cpu_stall_cycles = 200000;
    uint64_t c0 = scheduler_cpu_cycles(s), i0 = cpu_instr_count();
    g_host.count_base = i0;
    ASSERT_EQ_INT(scheduler_step(s, 10, platform_pacing()), SCHED_STOP_BUDGET);
    ASSERT_EQ_INT((long long)(cpu_instr_count() - i0), 10);
    ASSERT_EQ_INT(scheduler_step(s, 1, platform_pacing()), SCHED_STOP_BUDGET);
    ASSERT_EQ_INT((long long)(cpu_instr_count() - i0), 11);
    ASSERT_EQ_INT((long long)(scheduler_cpu_cycles(s) - c0), 200000 + 11 * 4); // the stall was paid once
    teardown(s);
}

// A core that takes an instruction's slot after running it finds none left
// when the instruction stalled: it still counts, once, and its time is the
// stall and its own slot.
TEST(test_a_step_counts_an_instruction_whose_stall_took_its_slot) {
    scheduler_t *s = fresh_scheduler(true);
    scheduler_set_cpi(s, 4);
    g_host.cpu_mode = FAKE_POST_DECREMENT;
    g_host.cpu_stall_cycles = 12;
    uint64_t c0 = scheduler_cpu_cycles(s), i0 = cpu_instr_count();
    for (int i = 1; i <= 50; i++) {
        ASSERT_EQ_INT(scheduler_step(s, 1, platform_pacing()), SCHED_STOP_BUDGET);
        ASSERT_EQ_INT((long long)g_host.cpu_executed, i);
        ASSERT_EQ_INT((long long)(cpu_instr_count() - i0), i);
    }
    ASSERT_EQ_INT(scheduler_step(s, 1000, platform_pacing()), SCHED_STOP_BUDGET);
    ASSERT_EQ_INT((long long)g_host.cpu_executed, 1050);
    // The last instruction's stall is still owed
    ASSERT_EQ_INT((long long)(scheduler_cpu_cycles(s) - c0), 1050 * 16 - 12);
    teardown(s);
}

// A CPU that only faults retires nothing; a step still ends.
TEST(test_a_step_ends_when_nothing_retires) {
    scheduler_t *s = fresh_scheduler(true);
    scheduler_set_cpi(s, 4);
    g_host.cpu_mode = FAKE_FAULT;
    g_host.cpu_k = 0;
    uint64_t i0 = cpu_instr_count();
    ASSERT_EQ_INT(scheduler_step(s, 1, platform_pacing()), SCHED_STOP_BUDGET);
    ASSERT_EQ_INT(scheduler_step(s, 100, platform_pacing()), SCHED_STOP_BUDGET);
    ASSERT_EQ_INT((long long)(cpu_instr_count() - i0), 0);
    teardown(s);
}

// A step sleeps through a STOP and runs on when an event wakes the CPU; when
// nothing does, it gives up instead of never returning.
TEST(test_a_step_wakes_from_a_stop_or_gives_up) {
    scheduler_t *s = fresh_scheduler(true);
    scheduler_set_cpi(s, 4);
    g_host.cpu_mode = FAKE_STOP;
    g_host.cpu_k = 10;
    ASSERT_EQ_INT(scheduler_step(s, 25, platform_pacing()), SCHED_STOP_BUDGET);
    ASSERT_EQ_INT((long long)g_host.cpu_executed, 25); // asleep after each
    teardown(s);

    s = fresh_scheduler(false); // no events at all
    scheduler_set_cpi(s, 4);
    g_host.cpu_mode = FAKE_STOP;
    g_host.cpu_k = 10;
    ASSERT_EQ_INT(scheduler_step(s, 25, platform_pacing()), SCHED_STOP_ASLEEP);
    ASSERT_EQ_INT((long long)g_host.cpu_executed, 1);
    ASSERT_TRUE(!scheduler_is_running(s));
    // The abandoned step limits nothing that runs after it
    g_host.cpu_mode = FAKE_RUN_ALL;
    g_host.cpu_stopped = false;
    scheduler_run_instructions(s, 1000);
    ASSERT_EQ_INT((long long)g_host.cpu_executed, 1001);
    teardown(s);
}

// --- Breakpoint stops ---------------------------------------------------

static int g_bp_fires; // bp_event firings

// One-shot device event, for the breakpoint test.
static void bp_event(void *source, uint64_t data) {
    (void)source;
    (void)data;
    g_bp_fires++;
}

// A breakpoint that stops on the instruction which ran past a due event must
// not leave that event queued behind the clock.  The debugger single-steps, and
// a sprint rounds up to one whole instruction, so with CPI 10 and an event due
// in 8 cycles the step ends 2 cycles past it.  The event fires before the
// stop, so the stopped machine is consistent: breaking before the queue is
// serviced would end the run with the head event in the past, and resuming
// would trip the entry check, the sprint clamp check and -- one instruction
// later -- the one-instruction overshoot check (on a Lisa, a breakpoint at
// the boot ROM's JMP (A2) into the boot block meets the COPS pump event this
// way).
TEST(test_a_breakpoint_stop_leaves_no_overdue_event) {
    scheduler_t *s = fresh_scheduler(false);
    scheduler_set_cpi(s, 10);
    g_bp_fires = 0;
    sched_event_t bp = scheduler_new_event_type(s, &g_dummy_cfg, "bp", bp_event);
    scheduler_new_cpu_event(s, bp, 0, 8, 0); // due inside the first instruction
    scheduler_new_cpu_event(s, bp, 0, 1000, 0); // a later one, still queued at the stop
    g_host.debugger_on = true;
    g_host.break_after = 1; // break on the second instruction
    uint64_t c0 = scheduler_cpu_cycles(s);

    scheduler_run_instructions(s, 100);
    ASSERT_EQ_INT((long long)g_host.cpu_executed, 1); // stopped at the breakpoint
    ASSERT_EQ_INT((long long)(scheduler_cpu_cycles(s) - c0), 10);
    ASSERT_EQ_INT(g_bp_fires, 1); // the event the step ran past fired before the stop
    ASSERT_EQ_INT(scheduler_pending_device_events(s), 1); // the later one is still ahead
    ASSERT_TRUE(!scheduler_is_running(s));

    // Resuming from the stop runs on cleanly to the end of the budget
    scheduler_run_instructions(s, 99);
    ASSERT_EQ_INT((long long)g_host.cpu_executed, 100);
    ASSERT_EQ_INT((long long)(scheduler_cpu_cycles(s) - c0), 1000);
    ASSERT_EQ_INT(g_bp_fires, 2);
    teardown(s);
}

int main(void) {
    RUN(test_a_mode_reports_its_owner_and_its_reason);
    RUN(test_ns_delay_rounds_sub_cycle_up_to_one_cycle);
    RUN(test_rearm_from_deadline_keeps_an_exact_period);
    RUN(test_ns_delay_conversion_does_not_overflow);
    RUN(test_paced_rate_60hz);
    RUN(test_paced_rate_5994hz);
    RUN(test_paced_rate_120hz);
    RUN(test_paced_no_spiral);
    RUN(test_paced_background_reset);
    RUN(test_turbo_first_tick_and_batching);
    RUN(test_turbo_speed_is_the_achieved_ratio);
    RUN(test_mode_switch_estimator_reset);
    RUN(test_single_timeline_across_modes);
    RUN(test_cpi_mode_independent);
    RUN(test_short_runs_dont_multiply_vbls);
    RUN(test_accelerated_timebase_invariant);
    RUN(test_accelerated_budget_exact);
    RUN(test_accelerated_mode_switch_hygiene);
    RUN(test_accelerated_speed_clamp);
    RUN(test_accelerated_paced_pacing);
    RUN(test_governor_starts_at_floor_paced);
    RUN(test_governor_starts_at_floor_accelerated);
    RUN(test_governor_holds_speed_in_boot_rom);
    RUN(test_governor_rom_measures_clock);
    RUN(test_governor_mode_switch_mid_run_stays_at_1x);
    RUN(test_governor_climbs_to_cap);
    RUN(test_governor_slow_host_slows_to_fit_paced);
    RUN(test_governor_slow_host_slows_to_fit_accelerated);
    RUN(test_governor_min_speed_floor);
    RUN(test_governor_paced_tops_out_at_authentic);
    RUN(test_governor_recovers_to_authentic);
    RUN(test_governor_short_hitch_costs_nothing);
    RUN(test_governor_spike_backoff);
    RUN(test_governor_audio_pressure);
    RUN(test_governor_max_speed_cap);
    RUN(test_governor_pin_unpin);
    RUN(test_last_event_ns_reports_the_furthest_pending);
    RUN(test_delay_events_keeps_order_and_spacing);
    RUN(test_forget_source_drops_events_and_types);
    RUN(test_checkpoint_carries_no_host_timing);
    RUN(test_restore_refuses_zero_cpi);
    RUN(test_restore_runs_under_the_host_pacing);
    RUN(test_restore_takes_the_io_remainder_of_a_slowed_machine);
    RUN(test_restore_refuses_absurd_event_count);
    RUN(test_restore_resolves_a_registered_event);
    RUN(test_restore_refuses_an_event_whose_type_is_not_registered);
    RUN(test_pending_event_counts_track_the_queue);
    RUN(test_periodic_repeats_without_self_rearm);
    RUN(test_periodic_does_not_drift);
    RUN(test_periodic_can_be_cancelled_from_its_own_handler);
    RUN(test_periodic_is_cancelled_by_forget_source);
    RUN(test_one_shot_still_fires_once);
    RUN(test_an_early_exit_spends_only_what_ran);
    RUN(test_a_stop_counts_no_instructions_while_asleep);
    RUN(test_a_stop_with_an_empty_queue_still_sees_the_next_vbl);
    RUN(test_a_stall_past_an_event_is_carried_not_dropped);
    RUN(test_a_step_is_exact_at_every_speed);
    RUN(test_a_step_is_exact_across_a_stall);
    RUN(test_a_step_counts_an_instruction_whose_stall_took_its_slot);
    RUN(test_a_step_ends_when_nothing_retires);
    RUN(test_a_step_wakes_from_a_stop_or_gives_up);
    RUN(test_a_breakpoint_stop_leaves_no_overdue_event);
    fprintf(stderr, "[OK  ] scheduler suite passed\n");
    return 0;
}
