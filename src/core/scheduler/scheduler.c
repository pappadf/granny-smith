// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// scheduler.c
// Event scheduler and timing control for Granny Smith.

// ============================================================================
// Includes
// ============================================================================

#include "scheduler.h"
#include "scheduler_internal.h"

#include "breadcrumb.h"
#include "check_facts.h"
#include "checkpoint.h"
#include "cpu.h"
#include "debug.h"
#include "display_class.h" // screen_frame_done
#include "governor.h"
#include "gs_assert.h"
#include "host_input.h" // system_keyboard_key_held
#include "log.h"
#include "memory.h"
#include "object.h"
#include "out.h"
#include "platform.h"
#include "platform_hooks.h"
#include "shell.h"
#include "system.h"
#include "value.h"
#include "vbuf.h"
#include "event/event.h"

LOG_CLASS(scheduler);

#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ============================================================================
// Constants and Macros
// ============================================================================

// MAC_VBL_FREQUENCY / MAC_VBL_PERIOD live in scheduler.h -- the display
// producers that raise their own frame event need the same number.
// Default cycles per instruction: the authentic average for the original
// 68000 Macs. Machines override this with one per-machine constant via
// scheduler_set_cpi(); CPI never depends on the pacing mode.
#define CYCLES_PER_INSTR_DEFAULT 12
// Fallback clock, used only until a machine calls scheduler_set_frequency().
// Every machine's scheduler is built with hw_profile_t.freq (its build
// parameters, scheduler_params_t), so no machine's timing
// depends on this value.  It is for the unit-test harness, which
// builds a scheduler with no profile behind it.
#define MAC_CPU_FREQUENCY 7833600.0
#define MAX_SANE_EVENTS   10000 // upper bound for event queue length sanity checks
// Bounds for plain-data fields restored from a checkpoint.  Real machines use
// a cpi of 1, 2, 4 or 10 (pdm/68040, tnt, 68030/lisa, plus), so 255 is the same
// ceiling scheduler.cpi already enforces on the writable attribute; the cycle
// bound is the one the old assert used.
#define MAX_SANE_CPI        255
#define MAX_SANE_CPU_CYCLES (1ULL << 60)

// Paced mode: hard cap on frame-units executed per host tick. A slow or
// stalled host makes vbl_acc_error grow; without a cap, each oversized burst
// lengthens the next tick's period — a positive-feedback catch-up spiral
// (up to ~60 frame-units piling into one tick before the >1 s guard resets).
// With the cap, a sustained-slow host simply lags real time by a bounded
// amount instead of freezing the UI in a wall of frames.
#define PACED_MAX_CATCHUP 4

// Unthrottled ("turbo") mode: fraction of the host tick period to fill with
// emulation, leaving the rest as idle headroom for the browser (rendering,
// input, GC). Raised from 0.5: with WebGL rendering and the SAB audio ring
// the browser work per tick is small, and reserving half of every slice was
// measured to cost exactly its share of turbo throughput; 0.7 keeps the UI
// responsive (in-browser bench terminal probes still answer promptly) while
// returning ~40% more turbo speed.
#define TURBO_HOST_HEADROOM 0.7

// scheduler_set_turbo_slice: 0 = the TURBO_HOST_HEADROOM rule above.
static double s_turbo_slice_secs = 0.0;

// The frame-unit hook (scheduler_set_frame_hook): NULL when nothing watches.
static scheduler_frame_hook_t s_frame_hook = NULL;

void scheduler_set_frame_hook(scheduler_frame_hook_t hook) {
    s_frame_hook = hook;
}

void scheduler_set_turbo_slice(double secs) {
    s_turbo_slice_secs = (isnan(secs) || secs < 0.0) ? 0.0 : secs;
}

// Host-timing estimators (paced main loop): weight of the newest sample in
// the exponentially weighted moving averages of the host loop period and the
// host cost of one frame-unit.  A per-sample weight, not a time constant: at a
// 120 Hz host the averages settle in half the wall time they take at 60 Hz.
// Host-side only -- nothing guest-visible depends on it.
#define HOST_EWMA_ALPHA 0.1
// Smoothing of turbo's achieved speed (turbo_ratio): about half a second of
// ticks at the 16 ms slice, so the figure settles rather than flickers
#define TURBO_RATIO_ALPHA 0.05
// Seed for the host-loop-period estimator: one 60 Hz display frame, the
// common browser requestAnimationFrame rate.  Only a starting point -- the
// EWMA converges on the real period within a few dozen ticks at any rate.
#define HOST_LOOP_PERIOD_SEED (1.0 / 60.0)

static void host_timing_reset(struct scheduler *s);

// ============================================================================
// Type Definitions
// ============================================================================
// struct event, event_type_t and struct scheduler live in scheduler_internal.h,
// shared with the scheduler's other translation units (the object-model
// glue, pacing, the governor).

// Checkpoint-friendly representation of an event (names instead of pointers)
typedef struct {
    uint64_t timestamp;
    char source_name[96]; // the path of the object whose state the source is
    char event_name[64];
    uint64_t data;
    // Without these a restored periodic fires once and stops -- the machine
    // would come back with its timers dead and nothing would say so.
    uint64_t interval_cycles;
    uint8_t periodic;
    uint8_t pad[7];
} event_as_checkpoint_t;

// ============================================================================
// Static Helpers
// ============================================================================

// Smaller of two values; typed functions, not a macro, so each argument is
// evaluated once.
static inline uint64_t min_u64(uint64_t a, uint64_t b) {
    return a < b ? a : b;
}
static inline uint32_t min_u32(uint32_t a, uint32_t b) {
    return a < b ? a : b;
}

// Returns the per-machine cycles-per-instruction constant (mode-independent).
// This is the *authentic* CPI; the effective CPI the sprints run on is
// derived from it and the speed in force.
static inline uint32_t avg_cycles_per_instr(struct scheduler *s) {
    GS_ASSERT(s != NULL);
    return s->saved.cpi;
}

// The largest effective CPI (x256) any speed can derive from an authentic
// one: the governor's floor, SPEED_X256_MIN, raises it by 256/SPEED_X256_MIN.
static inline uint32_t cpi_eff_x256_max(uint32_t cpi) {
    return (cpi << 8) * (SPEED_X256_ONE / SPEED_X256_MIN);
}

// How far past a due event one sprint may run, in cycles: one instruction,
// at whichever CPI is larger -- the authentic one the invariants were written
// against, or the effective one the sprint is actually sized in, which the
// governor can raise above it.  Rounded up: the effective CPI is fractional.
// Only the asserts read it, so GS_FAST (which compiles them out) has no
// caller and -Werror=unused-function would reject the definition.
#ifndef GS_FAST
static inline uint32_t max_overshoot_cycles(struct scheduler *s) {
    uint32_t eff = (s->cpi_eff_x256 + 255) >> 8;
    uint32_t cpi = avg_cycles_per_instr(s);
    return eff > cpi ? eff : cpi;
}
#endif

// The speed multiplier (x256) the CPU runs at right now under paced or
// accelerated pacing: the pinned setting if one is set (1x in paced, where a
// pin is inert), else the governor's current rung — clamped to the user's
// floor and cap either way.
uint32_t scheduler_current_speed_x256(struct scheduler *s) {
    GS_ASSERT(s != NULL);
    uint32_t sp;
    if (s->pacing.speed_x256 != SPEED_X256_AUTO) {
        // A pin: the accelerated multiplier, never below authentic
        sp = (s->pacing.mode == schedule_accelerated) ? s->pacing.speed_x256 : SPEED_X256_ONE;
        if (sp < SPEED_X256_ONE)
            sp = SPEED_X256_ONE;
    } else {
        sp = governor_speed_x256(&s->governor);
        if (sp < s->pacing.min_speed_x256)
            sp = s->pacing.min_speed_x256;
    }
    if (sp > s->pacing.max_speed_x256)
        sp = s->pacing.max_speed_x256;
    if (s->pacing.mode != schedule_accelerated && sp > SPEED_X256_ONE)
        sp = SPEED_X256_ONE; // paced tops out at the original's speed
    return sp;
}

// Re-derive the effective CPI (x256) from mode, authentic CPI and the current
// speed (pinned or governed), and clear the sub-cycle remainder so no
// fractional carry leaks across a mode/CPI/speed change. The effective CPI
// equals the authentic CPI at 1x; accelerated mode lowers it so more
// instructions fit in the same (real-time) cycle budget, and the governor
// raises it -- in paced and accelerated alike -- when the host cannot emulate
// a whole frame-unit per VBL period, so fewer instructions fit and the
// frame-units stay on time. Holding the cycle rate and tuning CPI is what
// keeps every cycle-derived peripheral clock (VIA φ2, sound scan, SCC
// fallback) real-time for free, in both directions.
//
// Only between sprints: current_cpu_cycles derives mid-sprint "now" from the
// slots run so far times cpi_eff_x256 plus cycle_frac_x256, so changing
// either inside a sprint would re-date the cycles already run (a reconcile
// does not help -- it keeps the executed slots in the product).  Every caller
// (machine build, restore, the pacing setters, the governor) runs between
// frames, and the assert holds them to it.
static void scheduler_update_cpi_eff(struct scheduler *s) {
    GS_ASSERT(s != NULL);
    GS_ASSERT(s->saved.cpi > 0);
    GS_ASSERTF(s->sprint_total == 0, "effective CPI changed mid-sprint (%u slots planned)", s->sprint_total);
    uint32_t eff = s->saved.cpi << 8;
    if (s->pacing.mode != schedule_unthrottled) {
        uint32_t sp = scheduler_current_speed_x256(s);
        if (sp != SPEED_X256_ONE) {
            eff = (uint32_t)(((uint64_t)s->saved.cpi << 16) / sp);
            if (eff == 0)
                eff = 1; // never a zero divisor (cpi 1 at the 8x cap is still 32)
        }
    }
    GS_ASSERT(eff <= cpi_eff_x256_max(s->saved.cpi));
    s->cpi_eff_x256 = eff;
    s->cycle_frac_x256 = 0;
    s->speed_changed = false;
    // The effective speed changed (a governor step, a pin, a mode switch):
    // say so once, here, where every path that changes it passes.
    if (scheduler_effective_speed_x256(s) != s->speed_reported_x256)
        scheduler_announce_speed(s);
}

void scheduler_announce_speed(struct scheduler *s) {
    if (!s)
        return;
    s->speed_reported_x256 = scheduler_effective_speed_x256(s);
    event_emitf(GS_EVENT_STATE, "{\"event\":\"speed\",\"x256\":%u}", (unsigned)s->speed_reported_x256);
}

// Returns the current cpu_cycles including in-progress sprint execution
static inline uint64_t current_cpu_cycles(struct scheduler *s) {
    GS_ASSERT(s != NULL);
    GS_ASSERT(s->sprint_burndown <= s->sprint_total);
    GS_ASSERT(s->saved.cpu_cycles < (1ULL << 60));

    // Base cycles plus cycles consumed in the current sprint. Fixed-point x256
    // with the carried sub-cycle remainder — exactly consistent with the
    // sprint's final accounting, so mid-sprint reads (VIA timers, event
    // scheduling) and the boundary bookkeeping agree to the cycle.
    uint64_t in_sprint = s->sprint_total - s->sprint_burndown;
    // Slots an early sprint end gave back (memory_end_sprint: an exception, a
    // STOP, a trace step) are not time the CPU spent: the sprint's own
    // accounting takes them off at its end, so a read between the early end
    // and that accounting must not count them either, or "now" jumps ahead
    // and an event armed from it lands late.  (I/O stall slots stay: they are
    // bus time, and the end-of-sprint accounting keeps them too.)
    if (g_sprint_io.burndown == &s->sprint_burndown)
        in_sprint -= (g_sprint_io.unrun_slots < in_sprint) ? g_sprint_io.unrun_slots : in_sprint;
    uint64_t result = s->saved.cpu_cycles + ((in_sprint * s->cpi_eff_x256 + s->cycle_frac_x256) >> 8);

    // Overflow check
    GS_ASSERT(result >= s->saved.cpu_cycles);
    return result;
}

// Validate all critical scheduler invariants at key transition points.
// GS_FAST (production profile): the full-queue walk itself is the cost — it
// runs at entry and exit of scheduler_run/scheduler_run_instructions — so the
// whole function compiles to nothing, not just its asserts.
#ifdef GS_FAST
static inline void scheduler_check_invariants(struct scheduler *s, const char *context) {
    (void)s;
    (void)context;
}
#else
static void scheduler_check_invariants(struct scheduler *s, const char *context) {
    if (s == NULL)
        return;

    // Sprint counter: burndown can never exceed total
    GS_ASSERTF(s->sprint_burndown <= s->sprint_total, "[%s] sprint_burndown(%u) > sprint_total(%u)", context,
               s->sprint_burndown, s->sprint_total);

    // cpu_cycles sanity: must be less than ~4.7M years at 7.8MHz
    GS_ASSERTF(s->saved.cpu_cycles < (1ULL << 60), "[%s] cpu_cycles overflow (%llu)", context,
               (unsigned long long)s->saved.cpu_cycles);

    // Mode must be valid
    GS_ASSERTF(s->pacing.mode == schedule_paced || s->pacing.mode == schedule_unthrottled ||
                   s->pacing.mode == schedule_accelerated,
               "[%s] invalid mode (%d)", context, s->pacing.mode);

    // Effective CPI: derived, nonzero, and never above what the governor's
    // floor can raise the authentic CPI to
    GS_ASSERTF(s->cpi_eff_x256 > 0 && s->cpi_eff_x256 <= cpi_eff_x256_max(s->saved.cpi),
               "[%s] cpi_eff_x256 out of range (%u)", context, s->cpi_eff_x256);
    GS_ASSERTF(s->cycle_frac_x256 < 256, "[%s] cycle_frac_x256 out of range (%u)", context, s->cycle_frac_x256);

    // Event queue: first event must not be too far in the past (allow one instruction's overshoot)
    if (s->cpu_events != NULL) {
        uint64_t now = current_cpu_cycles(s);
        uint32_t max_past = max_overshoot_cycles(s);
        GS_ASSERTF(s->cpu_events->timestamp + max_past >= now, "[%s] first event too far in past: ts=%llu now=%llu",
                   context, (unsigned long long)s->cpu_events->timestamp, (unsigned long long)now);
    }

    // Event queue internal ordering: timestamps must be non-decreasing, callbacks non-NULL
    if (s->cpu_events != NULL) {
        uint64_t prev_ts = 0;
        int idx = 0;
        for (event_t *e = s->cpu_events; e != NULL; e = e->next) {
            GS_ASSERTF(e->timestamp >= prev_ts, "[%s] event queue not sorted at index %d", context, idx);
            GS_ASSERTF(e->type != NULL, "[%s] NULL event type at index %d", context, idx);
            prev_ts = e->timestamp;
            idx++;
            // Guard against corrupted list
            GS_ASSERTF(idx <= MAX_SANE_EVENTS, "[%s] event queue too long or loop detected", context);
        }
    }

    // Timing accumulator sanity (warning only, not a hard assert)
    if (!isnan(s->vbl_acc_error)) {
        if (s->vbl_acc_error > 10.0 || s->vbl_acc_error < -10.0) {
            LOG_OBJ(s->object, 1, "[%s] vbl_acc_error out of bounds (%f)", context, s->vbl_acc_error);
        }
    }

    // CPU interface must remain valid
    GS_ASSERTF(s->cpu.run_sprint != NULL, "[%s] cpu interface is NULL", context);
}
#endif // GS_FAST

// Convenience macro to check invariants with automatic context
#define CHECK_INVARIANTS(s) scheduler_check_invariants((s), __func__)

// Convert CPU cycles to instruction count using the effective CPI (x256)
static uint64_t cycles_to_instructions(struct scheduler *restrict s, uint64_t cycles) {
    GS_ASSERT(s->cpi_eff_x256 > 0);

    uint64_t n = (cycles << 8) / s->cpi_eff_x256;

    // At least 1 instruction if any cycles remain
    if (n == 0 && cycles > 0)
        return 1;

    return n;
}

// Reconcile sprint counters so that cpu_instr_count() returns a stable value.
// Must be called before scheduling events mid-sprint.
// Does NOT update cpu_cycles — that happens at sprint boundaries.
// Idempotent, and a no-op outside a sprint (sprint_total == burndown == 0),
// so callers that may or may not be inside one call it unconditionally.
static void reconcile_sprint(struct scheduler *s) {
    GS_ASSERT(s != NULL);
    GS_ASSERT(s->sprint_burndown <= s->sprint_total);

    uint32_t executed = s->sprint_total - s->sprint_burndown;
    s->sprint_total = executed;
    s->sprint_burndown = 0;
    // The E-sync penalty reconstructs "now" as total_slots - *burndown: keep
    // it the slots consumed, not the planned sprint size, for the rest of the
    // instruction.
    if (g_sprint_io.burndown == &s->sprint_burndown)
        g_sprint_io.total_slots = executed;
}

// Validate that the CPU event queue is properly ordered.
// GS_FAST: compiled out — this walk runs on every event insertion (22,257×
// per emulated second during ASC playback).
#ifdef GS_FAST
static inline void validate_cpu_events(struct scheduler *s) {
    (void)s;
}
#else
static void validate_cpu_events(struct scheduler *s) {
    GS_ASSERT(s != NULL);

    uint32_t max_past = max_overshoot_cycles(s);
    uint64_t prev_ts = 0;
    int count = 0;

    // Only the head can lie in the past: the ordering asserted below bounds
    // every later entry by it.
    if (s->cpu_events != NULL)
        GS_ASSERTF(s->cpu_events->timestamp + max_past >= s->saved.cpu_cycles,
                   "timestamp too far in past (%llu vs cpu_cycles %llu)", (unsigned long long)s->cpu_events->timestamp,
                   (unsigned long long)s->saved.cpu_cycles);

    for (event_t *e = s->cpu_events; e != NULL; e = e->next) {
        count++;
        GS_ASSERTF(count <= MAX_SANE_EVENTS, "event queue too long or infinite loop (count=%d)", count);
        GS_ASSERT(e->type != NULL);
        GS_ASSERTF(e->timestamp >= prev_ts, "timestamp not increasing (%llu < %llu)", (unsigned long long)e->timestamp,
                   (unsigned long long)prev_ts);
        prev_ts = e->timestamp;
    }
}
#endif // GS_FAST

// ============================================================================
// Event allocation pool
// ============================================================================

// Events churn at the emulated-sample rate — the ASC FIFO drain re-arms one
// event per sample (22,257/s during audio playback), each a calloc at insert
// plus a free at fire.  Recycle them through a
// small LIFO free list instead.  The pool is process-global (event_t carries
// no per-scheduler state) and bounded; the live queue stays ~5 entries deep,
// so the cap covers any realistic burst.
#define EVENT_POOL_MAX 64
static event_t *s_event_pool = NULL; // LIFO free list, linked via ->next
static int s_event_pool_count = 0; // entries currently pooled

// Pop a recycled event (zeroed, like calloc) or fall back to the allocator.
static event_t *event_alloc(void) {
    event_t *e = s_event_pool;
    if (e != NULL) {
        s_event_pool = e->next;
        s_event_pool_count--;
        memset(e, 0, sizeof(*e));
        return e;
    }
    return (event_t *)calloc(1, sizeof(event_t));
}

// Return an event to the pool (or to the allocator once the pool is full).
static void event_free(event_t *e) {
    if (s_event_pool_count < EVENT_POOL_MAX) {
        e->next = s_event_pool;
        s_event_pool = e;
        s_event_pool_count++;
        return;
    }
    free(e);
}

// Insert an event into the queue, maintaining timestamp order
static event_t *insert_event_queue(event_t *queue, event_t *new_event) {
    GS_ASSERT(new_event != NULL);
    GS_ASSERT(new_event->type != NULL);
    GS_ASSERT(new_event->next == NULL);

    // Insert at head if queue is empty or new event fires first
    if (queue == NULL || new_event->timestamp < queue->timestamp) {
        new_event->next = queue;
        return new_event;
    }

    // Walk to insertion point
    event_t *cur = queue;
    while (cur->next != NULL && cur->next->timestamp <= new_event->timestamp)
        cur = cur->next;

    new_event->next = cur->next;
    cur->next = new_event;
    return queue;
}

// Create and insert a new event into the scheduler queue
static event_t *add_event_internal(struct scheduler *restrict s, event_type_t *type, uint64_t data, uint64_t cycles,
                                   uint64_t ns, bool periodic) {
    // Exactly one of cycles/ns must be non-zero
    GS_ASSERTF(cycles != 0 || ns != 0, "both cycles and ns are 0");
    GS_ASSERTF(!(cycles != 0 && ns != 0), "both cycles and ns are set");

    // A delay given in nanoseconds becomes cycles.  Split into whole seconds
    // and the sub-second rest so the multiply cannot overflow (the rest times
    // a 32-bit frequency stays under 2^62); the result is exactly
    // floor(ns * frequency / NS_PER_SEC).  A delay shorter than one cycle
    // rounds UP to one: the scheduler has no finer resolution, and truncating
    // to zero would fire the event at "now", ahead of the next instruction,
    // as if no delay had been asked for (and a periodic would spin).
    if (ns != 0) {
        GS_ASSERTF(ns / NS_PER_SEC <= UINT64_MAX / s->frequency, "event delay of %llu ns overflows the cycle count",
                   (unsigned long long)ns);
        cycles = (ns / NS_PER_SEC) * s->frequency + (ns % NS_PER_SEC) * s->frequency / NS_PER_SEC;
        if (cycles == 0)
            cycles = 1;
    }

    event_t *event = event_alloc();
    if (event == NULL)
        return NULL;

    event->type = type;
    event->data = data;
    event->periodic = periodic;
    event->interval_cycles = periodic ? cycles : 0;
    GS_ASSERTF(!periodic || cycles != 0, "periodic event with a zero interval would spin");

    // Timestamp relative to current time including in-sprint progress
    uint64_t now = current_cpu_cycles(s);
    event->timestamp = cycles + now;
    GS_ASSERT(event->timestamp >= now);

    s->cpu_events = insert_event_queue(s->cpu_events, event);
    return event;
}

// Total events dispatched since process start (diagnostic; exposed as
// scheduler.events_fired).  Process-global like the event pool.
uint64_t g_sched_events_fired = 0;

// The running sprint's state shared with the memory slow paths and the CPU
// (scheduler.h, "The sprint channel"): set up at each sprint's start and
// harvested at its end, here.
sprint_io_t g_sprint_io;

// Process all events in the queue that are due at or before current_time
static void process_event_queue(struct scheduler *s, uint64_t current_time) {
    event_t **queue = &s->cpu_events;

    while (*queue != NULL && (*queue)->timestamp <= current_time) {
        event_t *e = *queue;
        *queue = e->next;
        g_sched_events_fired++;

        if (e->periodic) {
            // Re-arm BEFORE the callback runs, and that ordering is
            // load-bearing.  The event is unlinked above, so a handler that
            // cancels itself with remove_event() or scheduler_forget_source()
            // would not find it -- and re-arming afterwards would then
            // silently reinstate what the handler just cancelled.  Inserting
            // first means both cancel paths see the next occurrence and
            // remove it, with no new API and no change to the callback
            // signature.
            //
            // The next deadline comes from the SCHEDULED time, not from
            // current_time, so a periodic does not drift the way a handler
            // re-arming itself from "now" does.
            event_t *next = event_alloc();
            if (next) {
                *next = *e;
                next->next = NULL;
                next->timestamp = e->timestamp + e->interval_cycles;
                *queue = insert_event_queue(*queue, next);
            }
        }

        // The handler may re-arm from the cycle this event was due at
        // (scheduler_event_deadline); a nested dispatch cannot happen, the
        // queue is only drained here.
        s->dispatching = true;
        s->dispatch_deadline = e->timestamp;
        (e->type->callback)(e->type->source, e->data);
        s->dispatching = false;
        event_free(e);
    }
}

// ============================================================================
// Shell Commands
// ============================================================================

// Event callback used by the run command to stop execution after a fixed
// instruction budget.  The scheduler is its own event source: the type is
// registered with source = the scheduler (scheduler_init) and the event is
// armed with source = the scheduler (scheduler_run_with_budget), which is
// what both the checkpoint name lookup and this cast rely on.
static void run_stop_event(void *source, uint64_t data) {
    (void)data;
    scheduler_t *s = (scheduler_t *)source;
    GS_ASSERT(s != NULL);
    scheduler_stop_reason(s, SCHED_STOP_BUDGET);
}

// Opens a mode: the run belongs to whoever is being served right now.
static void open_mode(struct scheduler *s, uint64_t instructions) {
    s->run_owner = platform_current_client();
    s->stop_reason = SCHED_STOP_NONE;
    s->mode_seq++;
    s->mode_open = true;
    s->mode_bounded = instructions != 0;
    s->running = true;
    event_emitf(GS_EVENT_STATE, "{\"event\":\"mode_started\",\"mode\":%u,\"owner\":%u,\"budget\":%llu}",
                (unsigned)s->mode_seq, (unsigned)s->run_owner, (unsigned long long)instructions);
}

// The main CPU's pc for the mode_ended event, 0 when no debug seam exists.
static uint32_t mode_pc(void) {
    const struct cpu_debug_if *d = system_cpu_debug_if();
    return d && d->get_pc ? d->get_pc(d->ctx) : 0;
}

// Reports the end of an open mode once `running` has dropped.
static void close_mode_if_stopped(struct scheduler *s) {
    if (!s->mode_open || s->running)
        return;
    s->mode_open = false;
    event_emitf(GS_EVENT_STATE,
                "{\"event\":\"mode_ended\",\"mode\":%u,\"owner\":%u,\"reason\":\"%s\",\"pc\":%u,"
                "\"instr_count\":%llu}",
                (unsigned)s->mode_seq, (unsigned)s->run_owner, sched_stop_reason_name(s->stop_reason),
                (unsigned)mode_pc(), (unsigned long long)cpu_instr_count());
}

// True on a machine that switched itself off, saying so.  Without a CPU to
// run, emulated time would rush on.
static bool refuse_switched_off(void) {
    if (!system_powered_off())
        return false;
    out_printf("the machine is switched off (machine.restart switches it on)\n");
    return true;
}

// Schedule a stop after `instructions` more instructions of execution.
// Returns false on overflow / zero-count / scheduler not initialised.
bool scheduler_run_with_budget(scheduler_t *s, uint64_t instructions) {
    GS_ASSERT(s != NULL);
    if (refuse_switched_off())
        return true;
    uint32_t eff_x256 = s->cpi_eff_x256;

    // Cancel any pending stop events from previous limited runs
    remove_event(s, s->ev_run_stop);

    if (instructions == 0) {
        // Run indefinitely (caller wants to step until externally stopped).
        open_mode(s, 0);
        return true;
    }
    if (instructions > UINT64_MAX / eff_x256)
        return false;

    // Effective-CPI conversion: exact (bit-identical to instructions * cpi)
    // whenever the effective CPI is the authentic integer one (paced/turbo)
    uint64_t cycles = (instructions * eff_x256) >> 8;
    if (cycles == 0)
        cycles = 1; // sub-cycle budget (accelerated, tiny N) still needs a nonzero delay
    scheduler_new_cpu_event(s, s->ev_run_stop, 0, cycles, 0);
    open_mode(s, instructions);
    return true;
}

// Run exactly `instructions` instructions (scheduler.h).
sched_stop_reason_t scheduler_step(scheduler_t *s, uint64_t instructions, const host_pacing_t *pacing) {
    GS_ASSERT(s != NULL);
    if (instructions == 0 || refuse_switched_off())
        return SCHED_STOP_NONE;
    // No cycle deadline: the count itself ends the run
    remove_event(s, s->ev_run_stop);
    s->step_left = instructions;
    s->step_sleep_cycles = 0;
    open_mode(s, instructions);
    while (s->running)
        scheduler_run_frame(s, pacing);
    // A breakpoint or a stop can end the step with instructions left
    s->step_left = 0;
    return s->stop_reason;
}

// How long, in VBL periods, a step waits for a sleeping CPU to wake: two always
// hold a VBL pulse, which wakes any machine that is still running an OS.
#define STEP_SLEEP_VBLS 2

// Ends a step whose CPU has slept (STOP, doze) for longer than any VBL can be
// away: nothing is going to wake it, and the step would never return.
static void step_note_sleep(struct scheduler *s, uint64_t cycles) {
    if (s->step_left == 0)
        return;
    s->step_sleep_cycles += cycles;
    if (s->step_sleep_cycles > (uint64_t)(STEP_SLEEP_VBLS * MAC_VBL_PERIOD * (double)s->frequency))
        scheduler_stop_reason(s, SCHED_STOP_ASLEEP);
}

// Counts the instruction a step's sprint ran, and ends the step with its last
// one.  Every sprint that entered the CPU counts, whatever it retired: a
// faulting instruction retires nothing, and a step that waited for a
// retirement would never return from a CPU that only faults.
static void step_note_instruction(struct scheduler *s) {
    if (s->step_left == 0)
        return;
    s->step_sleep_cycles = 0; // awake
    if (--s->step_left == 0)
        scheduler_stop_reason(s, SCHED_STOP_BUDGET);
}

// ============================================================================
// Lifecycle: Constructor
// ============================================================================

// Create and initialize a scheduler instance, optionally restoring from checkpoint
// Sanity-check the saved block a checkpoint just wrote into `s`.
//
// Everything `system_read_checkpoint_data` fills below is attacker-controlled:
// a checkpoint is a file the user supplies -- `checkpoint --load <path>`, a
// browser drag-and-drop, or the quick checkpoint written to OPFS every 15
// seconds -- and the build-ID gate is not a defence, because the build ID sits
// in the file and copies from any legitimate checkpoint.
//
// These checks were GS_ASSERT / GS_ASSERTF.  That was never a guard.
// gs_assert_fail() prints, pauses the scheduler and RETURNS, so even in a
// debug build execution continued into the operation the assert was standing
// in front of; and GS_FAST -- the wasm release profile and MODE=fast --
// compiles the call out entirely.  There was no build in which they protected
// anything.
//
// The cpi case was a live crash rather than a latent one.  `cpi` sits inside
// the restored block, and the next statement was
// `total_instructions = cpu_cycles / cpi`.  On WebAssembly -- the shipping
// target -- i64.div_u TRAPS when the divisor is zero, exactly as i32.div_s
// traps on INT_MIN / -1.  A
// crafted checkpoint therefore killed the browser tab, with no log line in the
// release build.  A zero cpi also poisons cpi_eff_x256, which two more divides
// depend on (:449, :1564).
//
// Returns false with the checkpoint flagged; scheduler_init then falls back to
// fresh-boot values so nothing runs on half-validated state in the window
// before system_checkpoint_load observes the error.
static bool scheduler_restore_saved_ok(const struct scheduler *s, checkpoint_t *checkpoint) {
    // What does not depend on the machine.  The remainders are checked
    // against the machine's own clock once its build has set it
    // (scheduler_restore_events).
    const char *bad = NULL;
    if (s->saved.cpi == 0 || s->saved.cpi > MAX_SANE_CPI)
        bad = "cycles-per-instruction out of range";
    else if (s->saved.cpu_cycles >= MAX_SANE_CPU_CYCLES)
        bad = "cycle counter out of range";

    if (!bad)
        return true;

    LOG_OBJ(s->object, 0, "Error: corrupt scheduler state in checkpoint (%s); refusing the restore", bad);
    checkpoint_set_error(checkpoint);
    return false;
}

pulse_t *scheduler_frame(struct scheduler *s) {
    return s ? &s->frame : NULL;
}

void scheduler_attach_cpu(struct scheduler *s, const sched_cpu_if_t *cpu) {
    GS_ASSERT(s != NULL);
    if (!cpu) {
        s->cpu = (sched_cpu_if_t){0};
        return;
    }
    GS_ASSERT(cpu->run_sprint != NULL && cpu->is_stopped != NULL && cpu->poll_interrupt != NULL);
    s->cpu = *cpu;
}

struct scheduler *scheduler_init(struct object *node) {
    // Zero-initialize to avoid uninitialized padding bytes
    struct scheduler *s = (struct scheduler *)calloc(1, sizeof(struct scheduler));
    if (s == NULL)
        return NULL;

    s->cpu_events = NULL;
    s->running = false;
    s->previous_time = host_time_ms() / 1000.0; // seconds
    host_timing_reset(s);
    s->frequency = (uint32_t)MAC_CPU_FREQUENCY;
    s->saved.cpi = CYCLES_PER_INSTR_DEFAULT;
    // The host's pacing reaches the machine when it becomes the active one
    // (system_install) and with every frame after; until then it is built at
    // the default.
    s->pacing = HOST_PACING_DEFAULT;
    s->num_event_types = 0;

    // Initialize sprint counters
    s->saved.total_instructions = 0;
    s->sprint_total = 0;
    s->sprint_burndown = 0;
    s->saved.cpu_cycles = 0;

    // Derive the transient governor + effective-CPI state (scheduler_load
    // derives it again -- neither is checkpointed) before anything can size
    // a sprint or read cycles.
    governor_reset(&s->governor);
    s->in_boot_rom = true; // a new machine starts in it (scheduler_load clears it)
    scheduler_update_cpi_eff(s);

    // Source = the scheduler itself; run_stop_event depends on it.
    s->ev_run_stop = scheduler_new_unsaved_event_type(s, s, "run_stop", run_stop_event);
    // VBL is not a scheduler event: every target injects it imperatively
    // via scheduler_run_frame() (see scheduler_main_loop / the headless pump),
    // so no 'vbl_tick' event type is registered and none is ever checkpointed.

    // Object-tree binding — instance_data is the scheduler itself.
    s->object = scheduler_object_new(node, s);

    return s;
}

// Load a saved scheduler over one as built: the saved block, the transient
// state derived from it (the governor, the effective CPI), then the event
// queue, into the empty queue the build left.  The machine is built before
// any block loads, so every event type is registered.
void scheduler_load(struct scheduler *s, checkpoint_t *checkpoint) {
    // Restore the saved block from the checkpoint
    system_read_checkpoint_data(checkpoint, &s->saved, sizeof(s->saved));

    // The four wall-clock fields are outside the saved block: the values
    // scheduler_init set still stand.

    if (!scheduler_restore_saved_ok(s, checkpoint)) {
        // Put the whole block back to the fresh-boot values, so
        // every later derivation runs on known-good numbers.  The checkpoint is already flagged;
        // system_checkpoint_load unwinds when it looks.
        s->saved.cpu_cycles = 0;
        s->saved.cpi = CYCLES_PER_INSTR_DEFAULT;
        s->saved.io_penalty_remainder = 0;
        s->saved.io_stall_slots = 0;
        s->saved.frame_cycles_left = 0;
        s->saved.total_instructions = 0;
    }

    // Whether the scheduler was running is not in the block: a restored
    // machine stays stopped, as built, until its caller runs it.
    s->sprint_total = 0;
    s->sprint_burndown = 0;
    governor_reset(&s->governor);
    s->in_boot_rom = false; // a restored machine is taken to be past it
    scheduler_update_cpi_eff(s);
    if (!checkpoint_has_error(checkpoint))
        scheduler_restore_events(s, checkpoint);
}

void scheduler_freeze_queue(struct scheduler *s, bool frozen) {
    if (s)
        s->queue_frozen = frozen;
}

// A post or a cancel while the queue is frozen (scheduler_freeze_queue).
static void queue_frozen_violation(const char *what, const event_type_t *t) {
    LOG(0, "Error: %s of event '%s' while a restored machine's blocks load (the queue is the scheduler's block)", what,
        t ? t->event_name : "?");
    GS_ASSERTF(false, "event %s while the queue is frozen: %s", what, t ? t->event_name : "?");
}

// ============================================================================
// Lifecycle: Destructor
// ============================================================================

// Free all resources associated with a scheduler instance
void scheduler_delete(struct scheduler *s) {
    if (!s)
        return;

    // Object-tree teardown — fires invalidators before any internal state goes.
    scheduler_object_delete(s->object);
    s->object = NULL;

    // Free pending CPU events (through the pool so a follow-up scheduler
    // instance can recycle them)
    event_t *e = s->cpu_events;
    while (e) {
        event_t *next = e->next;
        event_free(e);
        e = next;
    }
    for (int i = 0; i < s->num_event_types; i++)
        free(s->event_types[i]);
    free(s->event_types);
    free(s->source_objects);

    free(s);
}

// ============================================================================
// Lifecycle: Checkpointing
// ============================================================================

// Save scheduler state to a checkpoint
void scheduler_checkpoint(struct scheduler *restrict s, checkpoint_t *checkpoint) {
    GS_ASSERT(s != NULL && checkpoint != NULL);
    GS_ASSERT(s->cpu.run_sprint != NULL);
    GS_ASSERT(s->pacing.mode == schedule_paced || s->pacing.mode == schedule_unthrottled ||
              s->pacing.mode == schedule_accelerated);
    GS_ASSERT(s->saved.cpu_cycles < (1ULL << 60));
    GS_ASSERT(s->num_event_types >= 0 && s->num_event_types <= s->cap_event_types);

    validate_cpu_events(s);

    // Save the checkpointed block, then the queue
    system_write_checkpoint_data(checkpoint, &s->saved, sizeof(s->saved));
    scheduler_checkpoint_events(s, checkpoint);
}

// Save the event queue: the last block of a machine checkpoint, so its
// restore runs once every event source exists (scheduler_restore_events).
// Key saved events by their source's object (see the header).
void scheduler_set_source_key(struct scheduler *s, scheduler_source_key_fn fn, void *ctx) {
    s->source_key = fn;
    s->source_key_ctx = ctx;
}

// What a saved event of type `t` names its source by: the path of the object
// whose state the source is.  False (buf "") when the source is no object's.
// The source's key into `buf`: false when it has none, or when it does not
// fit `size` (a key cut short could name another object, or none).
static bool event_source_key(const struct scheduler *s, const event_type_t *t, char *buf, size_t size) {
    char full[OBJ_PATH_MAX];
    full[0] = '\0';
    bool found = false;
    for (int i = 0; i < s->n_source_objects && !found; i++)
        if (s->source_objects[i].source == t->source) {
            object_compute_path(s->source_objects[i].object, full, sizeof full);
            found = true;
        }
    if (!found && !(s->source_key && s->source_key(s->source_key_ctx, t->source, full, sizeof full)))
        full[0] = '\0';
    size_t n = strlen(full);
    if (n == 0 || n >= size) {
        buf[0] = '\0';
        return false;
    }
    memcpy(buf, full, n + 1);
    return true;
}

void scheduler_set_source_object(struct scheduler *s, const void *source, struct object *object) {
    if (!s || !source || !object)
        return;
    for (int i = 0; i < s->n_source_objects; i++)
        if (s->source_objects[i].source == source) {
            s->source_objects[i].object = object;
            return;
        }
    if (s->n_source_objects == s->cap_source_objects) {
        struct sched_source_object *n =
            gs_grow(s->source_objects, &s->cap_source_objects, (size_t)s->n_source_objects + 1, sizeof *n, 32);
        if (!n) {
            // Logged in every build: its events would not checkpoint
            LOG_OBJ(s->object, 0, "Error: out of memory naming an event source by object");
            return;
        }
        s->source_objects = n;
    }
    s->source_objects[s->n_source_objects++] = (struct sched_source_object){.source = source, .object = object};
}

bool scheduler_event_source(struct scheduler *s, sched_event_t ev, char *buf, size_t size) {
    const event_type_t *t = s ? ev : NULL;
    if (!t || size == 0) {
        if (size)
            buf[0] = '\0';
        return false;
    }
    return event_source_key(s, t, buf, size);
}

void scheduler_checkpoint_events(struct scheduler *restrict s, checkpoint_t *checkpoint) {
    GS_ASSERT(s != NULL && checkpoint != NULL);
    validate_cpu_events(s);

    // Convert event queue to checkpoint-friendly format (names instead of
    // pointers): the events of saved types only.  An unsaved type's events
    // (a run's stop, the debugger's mouse trace, AppleTalk's host-side
    // timers) stay queued in the running machine and are not the guest's.
    unsigned int num_events = 0;
    for (event_t *q = s->cpu_events; q; q = q->next) {
        if (q->type->saved)
            num_events++;
    }
    system_write_checkpoint_data(checkpoint, &num_events, sizeof(num_events));
    // calloc(0, …) is implementation-defined (some libc return NULL, some a 1-byte sentinel).
    // Skip the alloc entirely on an empty queue.
    event_as_checkpoint_t *events_to_save =
        num_events ? (event_as_checkpoint_t *)calloc(num_events, sizeof(event_as_checkpoint_t)) : NULL;
    if (num_events && !events_to_save) {
        // The write loop below indexed this unconditionally.  Flag the
        // checkpoint rather than writing through NULL; the count is already on
        // the stream, so the restore will refuse it as a short read.
        LOG_OBJ(s->object, 0, "Error: out of memory saving %u scheduler events", num_events);
        checkpoint_set_error(checkpoint);
        return;
    }

    event_t *e = s->cpu_events;
    for (unsigned int i = 0; i < num_events; i++, e = e->next) {
        // The events of unsaved types are skipped
        while (e && !e->type->saved)
            e = e->next;
        GS_ASSERT(e != NULL);
        if (!e)
            break;
        events_to_save[i].timestamp = e->timestamp;
        events_to_save[i].data = e->data;
        events_to_save[i].interval_cycles = e->interval_cycles;
        events_to_save[i].periodic = e->periodic ? 1u : 0u;
        memset(events_to_save[i].pad, 0, sizeof(events_to_save[i].pad));
        const event_type_t *t = e->type;
        {
            // A saved event names its source by the object's path: a source
            // that is no object's cannot be restored, so the save fails
            if (!event_source_key(s, t, events_to_save[i].source_name, sizeof(events_to_save[i].source_name))) {
                LOG_OBJ(s->object, 0, "Error: a pending '%s' event's source is not an object of the machine",
                        t->event_name);
                checkpoint_set_error(checkpoint);
            }
            memcpy(events_to_save[i].event_name, t->event_name, sizeof(events_to_save[i].event_name));
        }
    }

    if (num_events) {
        system_write_checkpoint_data(checkpoint, events_to_save, num_events * sizeof(event_as_checkpoint_t));
        free(events_to_save);
    }
}

// ============================================================================
// Operations
// ============================================================================

bool scheduler_check_block(checkpoint_t *cp, const char *path, check_facts_t *facts) {
    (void)path;
    struct scheduler_saved saved;
    system_read_checkpoint_data(cp, &saved, sizeof(saved));
    unsigned int num_events = 0;
    system_read_checkpoint_data(cp, &num_events, sizeof(num_events));
    if (checkpoint_has_error(cp))
        return false;
    const char *bad = NULL;
    if (saved.cpi == 0 || saved.cpi > MAX_SANE_CPI)
        bad = "cycles-per-instruction out of range";
    else if (saved.cpu_cycles >= MAX_SANE_CPU_CYCLES)
        bad = "cycle counter out of range";
    else if (num_events > MAX_SANE_EVENTS)
        bad = "too many pending events";
    if (bad) {
        LOG(0, "Error: corrupt scheduler state in checkpoint (%s)", bad);
        return false;
    }
    if (num_events == 0)
        return true;
    event_as_checkpoint_t *all = (event_as_checkpoint_t *)malloc((size_t)num_events * sizeof(event_as_checkpoint_t));
    if (!all)
        return false;
    system_read_checkpoint_data(cp, all, (size_t)num_events * sizeof(event_as_checkpoint_t));
    // Each pending event is a fact about its source: "event:<name>", counted
    // per source object (the invariants of the sources' classes read them)
    for (unsigned int i = 0; i < num_events && !checkpoint_has_error(cp); i++) {
        all[i].source_name[sizeof(all[i].source_name) - 1] = '\0';
        all[i].event_name[sizeof(all[i].event_name) - 1] = '\0';
        char name[sizeof all[i].event_name + 8];
        snprintf(name, sizeof name, "event:%s", all[i].event_name);
        check_fact_add(facts, all[i].source_name, name, 1);
    }
    free(all);
    return !checkpoint_has_error(cp);
}

// Restore the event queue saved by scheduler_checkpoint_events.  The caller
// reads it after constructing the whole machine, so every event source has
// registered its types: each saved event binds as it is read.
void scheduler_restore_events(struct scheduler *restrict s, checkpoint_t *checkpoint) {
    GS_ASSERT(s != NULL && checkpoint != NULL);

    // The build is done: the machine has set its clock.  The remainders are
    // checked against the clock it runs and the CPI the block carries (the
    // build's CPI is the power-on value, a parameter; the block's is the
    // current one, an override included).
    const char *bad = NULL;
    if (s->saved.io_penalty_remainder >= cpi_eff_x256_max(s->saved.cpi))
        bad = "I/O penalty remainder out of range"; // under one effective CPI, at whatever speed the machine ran
    else if (s->saved.frame_cycles_left > (uint64_t)(MAC_VBL_PERIOD * (double)s->frequency) + 2)
        bad = "VBL frame remainder out of range"; // at most one frame's cycles (scheduler_run_frame)
    if (bad) {
        LOG_OBJ(s->object, 0, "Error: corrupt scheduler state in checkpoint (%s); refusing the restore", bad);
        checkpoint_set_error(checkpoint);
        s->saved.io_penalty_remainder = 0;
        s->saved.io_stall_slots = 0;
        s->saved.frame_cycles_left = 0;
        return;
    }

    unsigned int num_events = 0;
    system_read_checkpoint_data(checkpoint, &num_events, sizeof(num_events));
    // An on-disk count drives the reads below, so it is checked before it is
    // used rather than asserted after.  MAX_SANE_EVENTS bounds it at ~10k
    // entries; the largest queue the corpus produces is orders of magnitude
    // smaller.
    if (checkpoint_has_error(checkpoint))
        return;
    if (num_events > MAX_SANE_EVENTS) {
        LOG_OBJ(s->object, 0, "Error: checkpoint claims %u pending events (cap %d); refusing the restore", num_events,
                MAX_SANE_EVENTS);
        checkpoint_set_error(checkpoint);
        return;
    }

    // The saved queue is the whole of what is pending, and it goes into an
    // empty one: a build arms no event (a device's timers are armed by its
    // power_on, which a restored machine does not run), and no load posts.
    if (!scheduler_queue_idle(s, "the event queue loads")) {
        checkpoint_set_error(checkpoint);
        return;
    }

    // Everything below comes off disk, so it is checked, not asserted: a
    // release build compiles GS_ASSERT out.  A saved event whose type nothing
    // registered -- a checkpoint from a different build -- or whose time is
    // already past fails the load, and with it the restore.
    if (num_events == 0)
        return;
    event_as_checkpoint_t *all = (event_as_checkpoint_t *)malloc((size_t)num_events * sizeof(event_as_checkpoint_t));
    if (!all) {
        LOG_OBJ(s->object, 0, "Error: out of memory restoring %u scheduler events", num_events);
        checkpoint_set_error(checkpoint);
        return;
    }
    system_read_checkpoint_data(checkpoint, all, (size_t)num_events * sizeof(event_as_checkpoint_t));
    for (unsigned int i = 0; i < num_events && !checkpoint_has_error(checkpoint); i++) {
        event_as_checkpoint_t saved = all[i];
        // Null-terminate defensively: the names came off disk.
        saved.source_name[sizeof(saved.source_name) - 1] = '\0';
        saved.event_name[sizeof(saved.event_name) - 1] = '\0';

        // The type of that name whose source is the object the path names:
        // exactly one, or the event cannot be bound
        int found = -1, matches = 0;
        for (int j = 0; j < s->num_event_types; j++) {
            if (strcmp(s->event_types[j]->event_name, saved.event_name) != 0)
                continue;
            char key[sizeof saved.source_name];
            if (event_source_key(s, s->event_types[j], key, sizeof key) && strcmp(key, saved.source_name) == 0) {
                if (found < 0)
                    found = j;
                matches++;
            }
        }
        if (matches > 1) {
            LOG_OBJ(s->object, 0, "Error: checkpoint's pending '%s.%s' event names %d event types", saved.source_name,
                    saved.event_name, matches);
            checkpoint_set_error(checkpoint);
            break;
        }
        if (found < 0) {
            LOG_OBJ(s->object, 0,
                    "Error: checkpoint holds a pending '%s.%s' event, and no such event type is registered",
                    saved.source_name, saved.event_name);
            checkpoint_set_error(checkpoint);
            break;
        }
        if (!s->event_types[found]->saved) {
            LOG_OBJ(s->object, 0, "Error: checkpoint holds a pending '%s.%s' event, a type no checkpoint carries",
                    saved.source_name, saved.event_name);
            checkpoint_set_error(checkpoint);
            break;
        }
        // The documented invariant: timestamp + one instruction >= cpu_cycles
        // (so an event that legitimately fired on the same cycle the
        // checkpoint was taken can still be restored).  The instruction is
        // measured at the largest effective CPI the saving machine could
        // have run at: its speed is host state the checkpoint does not carry.
        if (saved.timestamp + (cpi_eff_x256_max(avg_cycles_per_instr(s)) >> 8) < s->saved.cpu_cycles) {
            LOG_OBJ(s->object, 0,
                    "Error: checkpoint's '%s.%s' event is due at cycle %llu, before the saved clock (%llu)",
                    saved.source_name, saved.event_name, (unsigned long long)saved.timestamp,
                    (unsigned long long)s->saved.cpu_cycles);
            checkpoint_set_error(checkpoint);
            break;
        }

        event_t *e = event_alloc();
        GS_ASSERT(e != NULL);
        e->timestamp = saved.timestamp;
        e->type = s->event_types[found];
        e->data = saved.data;
        // A periodic with a zero interval would spin, so refuse it rather
        // than restore it -- this value came off disk like the rest.
        e->periodic = saved.periodic != 0 && saved.interval_cycles != 0;
        e->interval_cycles = e->periodic ? saved.interval_cycles : 0;
        s->cpu_events = insert_event_queue(s->cpu_events, e);
    }
    free(all);

    CHECK_INVARIANTS(s);
}

// Register a type, saved or not (scheduler_new_event_type / _unsaved_).
static sched_event_t new_event_type(struct scheduler *s, void *source, const char *event_name,
                                    event_callback_t callback, bool saved) {
    GS_ASSERT(s != NULL);
    GS_ASSERT(event_name != NULL && event_name[0] != '\0');
    GS_ASSERT(callback != NULL);

    // Registering the same (callback, source) again returns its handle, with
    // the name updated.  strncpy doesn't null-terminate on full fill; do it
    // explicitly so a shorter previous name doesn't leak past a longer one.
    for (int i = 0; i < s->num_event_types; i++) {
        event_type_t *t = s->event_types[i];
        if (t->callback == callback && t->source == source) {
            strncpy(t->event_name, event_name, sizeof(t->event_name) - 1);
            t->event_name[sizeof(t->event_name) - 1] = '\0';
            GS_ASSERTF(t->saved == saved, "event type %s registered both saved and unsaved", event_name);
            return t;
        }
    }

    // Saved events are bound back by their source's object and their name:
    // one source's two types of one name would bind a restored event to
    // whichever registered first.  (Two sources that are one object's are
    // caught when a restore binds: scheduler_restore_events.)
    for (int i = 0; i < s->num_event_types; i++)
        GS_ASSERTF(s->event_types[i]->source != source || strcmp(s->event_types[i]->event_name, event_name) != 0,
                   "one source has two event types named %s", event_name);
    if (s->num_event_types == s->cap_event_types) {
        event_type_t **n = gs_grow(s->event_types, &s->cap_event_types, (size_t)s->num_event_types + 1, sizeof *n, 64);
        if (!n) {
            LOG_OBJ(s->object, 0, "Error: out of memory registering event type %s", event_name);
            return NULL;
        }
        s->event_types = n;
    }
    event_type_t *et = (event_type_t *)calloc(1, sizeof(*et));
    if (!et) {
        LOG_OBJ(s->object, 0, "Error: out of memory registering event type %s", event_name);
        return NULL;
    }
    et->source = source;
    strncpy(et->event_name, event_name, sizeof(et->event_name) - 1);
    et->event_name[sizeof(et->event_name) - 1] = '\0';
    et->callback = callback;
    et->saved = saved;
    s->event_types[s->num_event_types++] = et;
    return et;
}

sched_event_t scheduler_new_event_type(struct scheduler *s, void *source, const char *event_name,
                                       event_callback_t callback) {
    return new_event_type(s, source, event_name, callback, true);
}

sched_event_t scheduler_new_unsaved_event_type(struct scheduler *s, void *source, const char *event_name,
                                               event_callback_t callback) {
    return new_event_type(s, source, event_name, callback, false);
}

// Schedule a new CPU event to fire after the specified number of cycles or nanoseconds
event_t *scheduler_new_cpu_event_ex(struct scheduler *s, sched_event_t ev, uint64_t data, uint64_t cycles, uint64_t ns,
                                    bool periodic) {
    GS_ASSERT(s != NULL);
    GS_ASSERT(s->cpu.run_sprint != NULL);
    // The handle comes from scheduler_new_event_type: a NULL one is a type
    // nobody registered (or a registration that failed).
    GS_ASSERTF(ev != NULL, "scheduler_new_cpu_event: no event type (register it with scheduler_new_event_type)");
    if (!ev)
        return NULL;

    // The cycles/ns checks name the culprit: a bare "both cycles and ns are
    // 0" identifies the scheduler, which is never the buggy component.
    GS_ASSERTF(cycles != 0 || ns != 0, "scheduler_new_cpu_event(%s): both cycles and ns are 0", ev->event_name);
    GS_ASSERTF(!(cycles != 0 && ns != 0), "scheduler_new_cpu_event(%s): both cycles and ns are set (%llu, %llu)",
               ev->event_name, (unsigned long long)cycles, (unsigned long long)ns);

    if (s->queue_frozen)
        queue_frozen_violation("post", ev);
    CHECK_INVARIANTS(s);
    validate_cpu_events(s);
    reconcile_sprint(s);

    event_t *result = add_event_internal(s, ev, data, cycles, ns, periodic);
    CHECK_INVARIANTS(s);
    return result;
}

// The cycle the event being dispatched was due at (see the header).
uint64_t scheduler_event_deadline(struct scheduler *s) {
    GS_ASSERT(s != NULL);
    GS_ASSERTF(s->dispatching, "scheduler_event_deadline outside an event callback");
    return s->dispatching ? s->dispatch_deadline : current_cpu_cycles(s);
}

// The cycle the earliest queued event of type `ev` is due at (see the header).
bool scheduler_event_due(const struct scheduler *s, sched_event_t ev, uint64_t *when) {
    if (!s || !ev)
        return false;
    for (event_t *e = s->cpu_events; e != NULL; e = e->next) { // sorted: the first is the earliest
        if (e->type == ev) {
            *when = e->timestamp;
            return true;
        }
    }
    return false;
}

// Schedule an event at an absolute cycle (see the header).
event_t *scheduler_new_cpu_event_at(struct scheduler *s, sched_event_t ev, uint64_t data, uint64_t when) {
    GS_ASSERT(s != NULL);
    GS_ASSERTF(ev != NULL, "scheduler_new_cpu_event_at: no event type (register it with scheduler_new_event_type)");
    if (!ev)
        return NULL;
    if (s->queue_frozen)
        queue_frozen_violation("post", ev);
    CHECK_INVARIANTS(s);
    validate_cpu_events(s);
    reconcile_sprint(s);

    // A deadline already behind "now" (a period shorter than the sprint's
    // overshoot) fires at once: the queue never holds the past.
    uint64_t now = current_cpu_cycles(s);
    event_t *event = event_alloc();
    if (event == NULL)
        return NULL;
    event->type = ev;
    event->data = data;
    event->periodic = false;
    event->interval_cycles = 0;
    event->timestamp = when > now ? when : now;
    s->cpu_events = insert_event_queue(s->cpu_events, event);
    CHECK_INVARIANTS(s);
    return event;
}

// The CPU clock in Hz (scheduler_set_frequency).
uint32_t scheduler_frequency(const struct scheduler *s) {
    return s ? s->frequency : 0;
}

// Unlink and free every queued event of type `ev` -- and, when match_data is
// set, with this data value.  The shared body of remove_event and
// remove_event_by_data.
static void remove_matching_events(struct scheduler *restrict s, sched_event_t ev, bool match_data, uint64_t data) {
    GS_ASSERT(s != NULL);
    if (!ev)
        return;
    if (s->queue_frozen)
        queue_frozen_violation("cancel", ev);

    event_t **q = &s->cpu_events;
    while (*q != NULL) {
        event_t *e = *q;
        if (e->type == ev && (!match_data || e->data == data)) {
            *q = e->next;
            event_free(e);
        } else {
            q = &e->next;
        }
    }
    CHECK_INVARIANTS(s);
}

// Move every queued event of type `ev` `ns` later, keeping their order among
// themselves (they are re-inserted in queue order, and an insert goes after
// equal timestamps).  Only later, never sooner, so the sprint in progress
// needs no shortening: at worst it ends at an instant where nothing is due.
void scheduler_delay_events(struct scheduler *restrict s, sched_event_t ev, uint64_t ns) {
    GS_ASSERT(s != NULL);
    if (!ev || ns == 0)
        return;
    if (s->queue_frozen)
        queue_frozen_violation("delay", ev);
    uint64_t cycles = (ns / NS_PER_SEC) * s->frequency + (ns % NS_PER_SEC) * s->frequency / NS_PER_SEC;
    if (cycles == 0)
        cycles = 1;

    // Unlink the matching events, in queue order
    event_t *moved = NULL, **tail = &moved;
    event_t **q = &s->cpu_events;
    while (*q != NULL) {
        event_t *e = *q;
        if (e->type == ev) {
            *q = e->next;
            e->next = NULL;
            *tail = e;
            tail = &e->next;
        } else {
            q = &e->next;
        }
    }
    // And put them back, later
    while (moved != NULL) {
        event_t *e = moved;
        moved = e->next;
        e->next = NULL;
        e->timestamp += cycles;
        s->cpu_events = insert_event_queue(s->cpu_events, e);
    }
    CHECK_INVARIANTS(s);
}

// Cancel every pending event of type `ev`
void remove_event(struct scheduler *restrict s, sched_event_t ev) {
    remove_matching_events(s, ev, false, 0);
}

// Cancel the pending events of type `ev` with this data value
void remove_event_by_data(struct scheduler *restrict s, sched_event_t ev, uint64_t data) {
    remove_matching_events(s, ev, true, data);
}

// Drop everything the scheduler still holds for `source`: every queued event
// of its types, and the types themselves (their handles die with them).
//
// One call per destructor, keyed on the object alone, so the cleanup cannot
// be half-done the way N-types-N-remove_event calls repeatedly was (a survey
// found 27 of 38 device destructors leaking at least one queued event).
//
// remove_event() stays: cancelling ONE pending thing on a live device is a
// different operation from "this object is going away".
//
// DESTRUCTORS ONLY -- see the header.  Removing the type registrations is what
// makes this unsafe on a live device, and also what makes it complete on a
// dying one.
//
// Safe to call with a source the scheduler has never seen.
void scheduler_forget_source(struct scheduler *restrict s, void *source) {
    GS_ASSERT(s != NULL);
    if (source == NULL)
        return;

    // Queued events first -- these are the dangling pointers that matter.
    event_t **q = &s->cpu_events;
    while (*q != NULL) {
        if ((*q)->type->source == source) {
            event_t *to_remove = *q;
            *q = to_remove->next;
            event_free(to_remove);
        } else {
            q = &(*q)->next;
        }
    }

    // Then the types.  Compact rather than tombstone: the table is scanned
    // linearly by both checkpoint paths, and a hole would have to be skipped.
    int out = 0;
    for (int i = 0; i < s->num_event_types; i++) {
        if (s->event_types[i]->source == source) {
            free(s->event_types[i]);
            continue;
        }
        s->event_types[out++] = s->event_types[i];
    }
    s->num_event_types = out;
}

bool scheduler_queue_idle(const struct scheduler *s, const char *when) {
    if (!s || !s->cpu_events)
        return true;
    for (const event_t *e = s->cpu_events; e; e = e->next)
        LOG_OBJ(s->object, 0, "Error: %s with a '%s' event pending (a build arms no event)", when, e->type->event_name);
    GS_ASSERTF(false, "the event queue is not empty when %s", when);
    return false;
}

// Number of events currently queued.
int scheduler_pending_events(const struct scheduler *s) {
    GS_ASSERT(s != NULL);
    int n = 0;
    for (const event_t *e = s->cpu_events; e != NULL; e = e->next)
        n++;
    return n;
}

// Number of queued events that belong to an OBJECT, i.e. carry a non-NULL
// source -- what the teardown backstop counts.
int scheduler_pending_device_events(const struct scheduler *s) {
    GS_ASSERT(s != NULL);
    int n = 0;
    for (const event_t *e = s->cpu_events; e != NULL; e = e->next)
        if (e->type->source != NULL)
            n++;
    return n;
}

// Number of registered event types.
int scheduler_event_type_count(const struct scheduler *s) {
    GS_ASSERT(s != NULL);
    return s->num_event_types;
}

sched_event_t scheduler_event_type_at(const struct scheduler *s, int i) {
    return s && i >= 0 && i < s->num_event_types ? s->event_types[i] : NULL;
}

const char *scheduler_event_type_name(sched_event_t ev) {
    return ev ? ev->event_name : NULL;
}

bool scheduler_event_type_saved(sched_event_t ev) {
    return ev && ev->saved;
}

// Whether an event of type `ev` is pending
bool has_event(struct scheduler *restrict s, sched_event_t ev) {
    GS_ASSERT(s != NULL);
    for (event_t *e = ev ? s->cpu_events : NULL; e != NULL; e = e->next) {
        if (e->type == ev)
            return true;
    }
    return false;
}

int scheduler_count_events(const struct scheduler *s, sched_event_t ev) {
    int n = 0;
    for (const event_t *e = s && ev ? s->cpu_events : NULL; e != NULL; e = e->next)
        if (e->type == ev)
            n++;
    return n;
}

// When the LAST event of type `ev` still queued is due, in emulated
// nanoseconds on the same clock as scheduler_time_ns; 0 if none is queued.
// Read-only, and the same walk has_event does.
//
// keyboard.type needs it: each call paces its transitions one spacing apart
// and has to start after whatever a previous call left in flight.  Asking
// the queue, rather than keeping a shadow field, cannot drift, and it
// survives a checkpoint restore for free -- the events are restored, so the
// answer is too.
double scheduler_last_event_ns(struct scheduler *restrict s, sched_event_t ev) {
    GS_ASSERT(s != NULL);

    uint64_t last = 0;
    for (event_t *e = ev ? s->cpu_events : NULL; e != NULL; e = e->next)
        if (e->type == ev && e->timestamp > last)
            last = e->timestamp;
    return (double)last * (1e9 / (double)s->frequency);
}

// Returns the current cpu_cycles including in-progress sprint execution
uint64_t scheduler_cpu_cycles(struct scheduler *restrict s) {
    GS_ASSERT(s != NULL);
    return current_cpu_cycles(s);
}

double scheduler_sleep_host_ms(struct scheduler *s) {
    return s ? s->sleep_host_ms : 0;
}

// Get current emulated time in nanoseconds
double scheduler_time_ns(struct scheduler *restrict s) {
    uint64_t cycles = scheduler_cpu_cycles(s);
    return (double)cycles * (1e9 / (double)s->frequency);
}

uint64_t scheduler_instr_count(struct scheduler *s) {
    if (s == NULL)
        return 0;
    GS_ASSERT(s->sprint_burndown <= s->sprint_total);
    uint32_t in_sprint = s->sprint_total - s->sprint_burndown;
    // Mid-sprint, the slots consumed so far are not all instructions: I/O
    // stall (phantom) slots and the slots an early sprint end gave back
    // (memory_end_sprint: a bus error, a machine check, a STOP) burned the
    // burndown too.  The sprint's own accounting takes both off at its end,
    // so take them off here as well -- otherwise a count read inside the
    // sprint (an exception-ring entry recorded right after the fault ended
    // the sprint, a log record) runs ahead of every later read.
    if (g_sprint_io.burndown == &s->sprint_burndown) {
        uint32_t not_run = g_sprint_io.phantom_instructions + g_sprint_io.unrun_slots;
        in_sprint = (in_sprint > not_run) ? in_sprint - not_run : 0;
    }
    return s->saved.total_instructions + in_sprint;
}

// Get the total number of CPU instructions executed so far
uint64_t cpu_instr_count(void) {
    return scheduler_instr_count(system_scheduler());
}

// Reconcile sprint counters (public API for external callers like IRQ handlers)
void cpu_reschedule(struct scheduler *s) {
    if (s == NULL)
        return;
    reconcile_sprint(s);
}

const char *sched_stop_reason_name(sched_stop_reason_t reason) {
    switch (reason) {
    case SCHED_STOP_NONE:
        return "none";
    case SCHED_STOP_BUDGET:
        return "budget";
    case SCHED_STOP_BREAKPOINT:
        return "breakpoint";
    case SCHED_STOP_REQUEST:
        return "stop_request";
    case SCHED_STOP_CANCELLED:
        return "cancelled";
    case SCHED_STOP_ASSERT:
        return "assert";
    case SCHED_STOP_ASLEEP:
        return "asleep";
    }
    return "?";
}

// Stop the scheduler immediately, halting CPU execution
void scheduler_stop_reason(struct scheduler *restrict s, sched_stop_reason_t reason) {
    GS_ASSERT(s != NULL);
    if (s->running)
        s->stop_reason = reason;
    s->running = false;
    reconcile_sprint(s);
    // A stop from outside a frame (a scheduler.stop leaf between ticks, a
    // signal) is reported here; one from inside (budget, breakpoint) at the
    // end of the frame, once the sprint has settled.
    if (!s->in_frame)
        close_mode_if_stopped(s);
}

void scheduler_stop(struct scheduler *restrict s) {
    scheduler_stop_reason(s, SCHED_STOP_REQUEST);
}

bool scheduler_stop_owned(struct scheduler *restrict s, uint32_t owner) {
    GS_ASSERT(s != NULL);
    if (!s->running || (owner != 0 && s->run_owner != owner))
        return false;
    scheduler_stop_reason(s, SCHED_STOP_REQUEST);
    return true;
}

bool scheduler_stopped_by_request(const struct scheduler *s) {
    return s && !s->running && s->stop_reason == SCHED_STOP_REQUEST;
}

uint32_t scheduler_run_owner(struct scheduler *restrict s) {
    return s ? s->run_owner : 0;
}

void scheduler_perf_take(struct scheduler *s, scheduler_perf_t *out) {
    memset(out, 0, sizeof *out);
    out->turbo_ratio = NAN;
    if (!s) {
        out->mode = "none";
        return;
    }
    out->mode = s->pacing.mode == schedule_unthrottled   ? "turbo"
                : s->pacing.mode == schedule_accelerated ? "accelerated"
                                                         : "paced";
    out->ticks = s->perf_ticks;
    out->vbls = s->perf_vbls;
    out->vbls_max = s->perf_vbls_max;
    out->behind = s->perf_behind;
    out->run_ms = s->perf_run_ms;
    out->run_ms_max = s->perf_run_ms_max;
    out->host_ms_per_vbl = s->host_secs_per_vbl * 1000.0;
    out->host_ms_per_loop = s->host_secs_per_loop * 1000.0;
    out->speed = scheduler_effective_speed_x256(s) / 256.0;
    out->turbo_ratio = s->turbo_ratio;
    out->governor_rung = s->governor.rung;
    s->perf_ticks = s->perf_vbls = s->perf_behind = 0;
    s->perf_vbls_max = 0;
    s->perf_run_ms = s->perf_run_ms_max = 0;
}

uint32_t scheduler_mode_id(struct scheduler *restrict s) {
    return s ? s->mode_seq : 0;
}

bool scheduler_mode_bounded(struct scheduler *restrict s) {
    return s && s->mode_bounded;
}

// Check if the scheduler is currently running
bool scheduler_is_running(struct scheduler *restrict s) {
    if (!s)
        return false;
    return s->running;
}

// Run under the host's pacing from now on.  Nothing to do when it is what
// the scheduler already runs under; otherwise re-derive.
void scheduler_apply_pacing(struct scheduler *restrict s, const host_pacing_t *pacing) {
    if (!s || !pacing)
        return;
    if (s->pacing.mode == pacing->mode && s->pacing.speed_x256 == pacing->speed_x256 &&
        s->pacing.min_speed_x256 == pacing->min_speed_x256 && s->pacing.max_speed_x256 == pacing->max_speed_x256)
        return;
    if (s->pacing.mode != pacing->mode) {
        // Estimator hygiene: reset the pacing estimators on every mode switch
        // so burst-shaped estimates from one mode don't leak into the first
        // ticks of the other (e.g. turbo's host_secs_per_vbl into paced
        // catch-up math).
        host_timing_reset(s);
    }
    s->pacing = *pacing;
    // Any change of mode, speed, floor or cap symmetrically re-derives the
    // effective CPI and clears the sub-cycle remainder, so no governed or
    // accelerated speed leaks across the change.  The governor restarts from
    // the authentic speed with fresh estimators -- on a machine that has
    // already run, staying there rather than starting again at the floor:
    // the floor start is for a fresh boot (the boot chime on a host that
    // cannot keep up), and on a running machine it showed as 0.25x for half
    // a second after every speed-mode click.
    if (scheduler_instr_count(s) > 0)
        governor_reset_running(&s->governor);
    else
        governor_reset(&s->governor);
    scheduler_update_cpi_eff(s);
}

// How fast the emulated machine runs against the original, x256 fixed point
// (256 = 1x): the CPU multiplier times the rate its clock runs at against
// real time.  In paced and accelerated the clock is held to real time, so
// this is the multiplier alone -- the governor's pick (1x unless the host
// fell behind) or, in accelerated, the pin or the governor's rung.  In
// unthrottled the multiplier is 1 and the clock outruns real time, so it is
// the measured ratio of emulated to host time (turbo_ratio), quantized to a
// tenth below 10x and to a whole number above, so the figure changes a few
// times a second at most; 1x until the first tick has measured it (and on
// the headless pump, which never ticks).  It is what a UI displays as "how
// much faster (or slower) than the original this machine is running" -- a
// slowly-varying, core-driven signal, announced on change (speed event).
uint32_t scheduler_effective_speed_x256(struct scheduler *restrict s) {
    if (!s)
        return SPEED_X256_ONE;
    if (s->pacing.mode == schedule_unthrottled) {
        if (isnan(s->turbo_ratio) || s->turbo_ratio <= 0.0)
            return SPEED_X256_ONE;
        double q = s->turbo_ratio < 10.0 ? floor(s->turbo_ratio * 10.0 + 0.5) / 10.0 : floor(s->turbo_ratio + 0.5);
        uint32_t x = (uint32_t)(q * 256.0 + 0.5);
        return x > 0 ? x : 1;
    }
    return scheduler_current_speed_x256(s);
}

uint32_t scheduler_cpu_speed_x256(const struct scheduler *s) {
    return s ? (uint32_t)(((uint64_t)s->saved.cpi << 16) / s->cpi_eff_x256) : SPEED_X256_ONE;
}

// Set the CPU clock frequency in Hz
void scheduler_set_frequency(struct scheduler *restrict s, uint32_t frequency_hz) {
    if (!s)
        return;
    GS_ASSERT(frequency_hz > 0);
    s->frequency = frequency_hz;
    // The VIA E-clock period (783.360 kHz) in CPU cycles x256 for the
    // E-synchronized I/O penalty (memory_io_esync_penalty), published per
    // sprint. Machines without esync-flagged I/O ranges simply never read it.
    s->esync_period_x256 = (uint32_t)(((uint64_t)frequency_hz * 256 + 783360 / 2) / 783360);
}

// Set the E-clock period as a whole number of CPU cycles, for a machine whose
// 6522s sit on the 68000's own E (CPU/10) rather than a 783.36 kHz clock
void scheduler_set_esync_divider(struct scheduler *restrict s, uint32_t cpu_cycles_per_e) {
    if (!s)
        return;
    GS_ASSERT(cpu_cycles_per_e > 0);
    s->esync_period_x256 = cpu_cycles_per_e << 8;
}

// Set the per-machine cycles-per-instruction constant (mode-independent)
void scheduler_set_cpi(struct scheduler *restrict s, uint32_t cpi) {
    if (!s)
        return;
    GS_ASSERT(cpi > 0);
    s->saved.cpi = cpi;
    // The effective CPI is derived from the authentic one; keep it in step
    scheduler_update_cpi_eff(s);
}

void scheduler_set_rom_measures_clock(struct scheduler *s) {
    if (s)
        s->rom_measures_clock = true;
}

void scheduler_reset(struct scheduler *s) {
    GS_ASSERT(s != NULL);
    s->in_boot_rom = true;
    s->boot_reads_known = false;
    // Back to 1x.  A machine slowed below it for a host that cannot keep up
    // stays slowed, unless its ROM would measure that.
    uint32_t speed = governor_speed_x256(&s->governor);
    if (speed > SPEED_X256_ONE || (speed < SPEED_X256_ONE && s->rom_measures_clock)) {
        governor_reset_running(&s->governor);
        // The guest's own RESET arrives mid-sprint, where the effective CPI
        // may not change: end the sprint, and the run loop re-derives it.
        s->speed_changed = true;
        reconcile_sprint(s);
    }
}

// The highest speed at which the boot ROM's timing loops still count right.
// The 68K ROMs count the DBRA loops that fit in a millisecond, one
// instruction each, into 16-bit globals (TimeDBRA): past 65,535 the count is
// lost and Mac OS divides by zero.  The Power Macs' ROMs measure their clock,
// or give up on the Cuda after a fixed number of polls; at their instruction
// rates this comes out at 1x.
static uint32_t boot_rom_speed_max_x256(const struct scheduler *s) {
    uint64_t x = ((uint64_t)65535 * 1000 * s->saved.cpi << 8) / s->frequency;
    return x < SPEED_X256_ONE ? SPEED_X256_ONE : x > SPEED_X256_MAX ? SPEED_X256_MAX : (uint32_t)x;
}

// Whether the boot ROM still runs: until the guest's first disk read, when
// its self test and calibrations are behind it.  How long that takes depends
// on the model and the RAM the ROM tests, so no instruction count names it.
static bool still_in_boot_rom(struct scheduler *s) {
    if (!s->in_boot_rom)
        return false;
    uint64_t sum = system_disk_reads();
    s->in_boot_rom = !(s->boot_reads_known && sum > s->boot_reads);
    s->boot_reads = sum; // a lower sum (a disk taken out) is a new baseline
    s->boot_reads_known = true;
    return s->in_boot_rom;
}

// Run the scheduler for a specified number of instructions
void scheduler_run_instructions(struct scheduler *restrict s, uint64_t n) {
    GS_ASSERT(s != NULL);
    GS_ASSERT(s->cpu.run_sprint != NULL);
    GS_ASSERT(s->pacing.mode == schedule_paced || s->pacing.mode == schedule_unthrottled ||
              s->pacing.mode == schedule_accelerated);

    CHECK_INVARIANTS(s);

    if (s->cpu_events != NULL)
        GS_ASSERT(s->cpu_events->timestamp >= s->saved.cpu_cycles);

    const sched_cpu_if_t *cpu = &s->cpu;
    s->running = true;

    // Check once at loop entry whether debugger is engaged
    debug_t *debugger = system_debug();
    bool debugger_active = debug_active(debugger);

    // Cycle budget at the effective CPI (exactly n * cpi when it is the
    // authentic integer CPI — paced/turbo budgets stay bit-identical).  A
    // count whose product would overflow saturates: it means "run on", and
    // the run ends long before 2^56 cycles for some other reason.
    uint64_t remaining_cycles = (n > UINT64_MAX / s->cpi_eff_x256) ? (UINT64_MAX >> 8) : ((n * s->cpi_eff_x256) >> 8);

    // The probes below run after each instruction: tell the debugger where
    // the first one starts, for the breakpoint resume skip.
    if (debugger_active)
        debug_note_pc(false);

    // When the current sleep (a run of stopped iterations) began on the host
    // clock, negative while awake: the clock is read once per sleep and once
    // per wake-up, not per event slept through
    double sleep_t0 = -1;

    while (remaining_cycles > 0) {
        GS_ASSERT(s->sprint_burndown <= s->sprint_total);
        if (s->speed_changed)
            scheduler_update_cpi_eff(s); // a reset since the last sprint (scheduler_reset)

        // If the CPU executed STOP (e.g. the Lisa OS scheduler's Pause), it has
        // suspended instruction fetch until an interrupt.  Don't burn billions
        // of instructions spinning — advance emulated time straight to the next
        // scheduled event so its interrupt can wake the CPU.  Idle time consumes
        // the cycle budget but executes no instructions (the correct behaviour).
        if (cpu->is_stopped(cpu->ctx)) { // Take any interrupt already pending at entry FIRST — e.g. the VBL,
            // which the frame tick asserts just before this loop for only a short
            // retrace window.  Advancing to the next event before checking could
            // skip past (and clear) that window, dropping the heartbeat.
            cpu->poll_interrupt(cpu->ctx);
            if (cpu->is_stopped(cpu->ctx)) { // still halted: sleep until the next event
                if (sleep_t0 < 0)
                    sleep_t0 = host_time_ms();
                // With nothing queued, sleep out the budget instead: the
                // frame then completes and the next one pulses the VBL,
                // which is what wakes a STOP'd Mac whose queue has run dry.
                // Ending the run here left the frame open (advanced == 0,
                // frame_cycles_left unchanged), so no VBL ever came and the
                // machine stood still while reporting running.
                uint64_t cte = remaining_cycles;
                if (s->cpu_events != NULL)
                    cte = (s->cpu_events->timestamp > s->saved.cpu_cycles)
                              ? (s->cpu_events->timestamp - s->saved.cpu_cycles)
                              : 0;
                uint64_t advance = min_u64(cte, remaining_cycles);
                remaining_cycles -= advance;
                s->saved.cpu_cycles += advance;
                process_event_queue(s, s->saved.cpu_cycles);
                cpu->poll_interrupt(cpu->ctx); // event may have raised the IPL → take it (clears stopped)
                step_note_sleep(s, advance);
                if (s->step_left != 0 && !s->running)
                    break; // the step ended asleep, or an event stopped it
            }
            continue;
        }
        if (sleep_t0 >= 0) { // awake again: the sleep ends here
            s->sleep_host_ms += host_time_ms() - sleep_t0;
            sleep_t0 = -1;
        }

        // What ran since the last sprint may have changed the instruments
        if (debugger_active)
            debug_sites_sync(debugger);

        uint64_t cycles_to_execute = remaining_cycles;

        // Clamp to next event if one exists
        if (s->cpu_events != NULL) {
            GS_ASSERT(s->cpu_events->timestamp >= s->saved.cpu_cycles);

            uint64_t cycles_to_event =
                (s->cpu_events->timestamp > s->saved.cpu_cycles) ? s->cpu_events->timestamp - s->saved.cpu_cycles : 0;
            cycles_to_execute = min_u64(cycles_to_event, remaining_cycles);
        }

        // Convert cycles to instructions for sprint (at least one whenever
        // any cycles remain -- cycles_to_instructions rounds that case up).
        // Clamp rather than cast: a huge budget must not wrap to a tiny sprint
        uint64_t instr_budget = cycles_to_instructions(s, cycles_to_execute);
        uint32_t instr_to_exec = instr_budget > UINT32_MAX ? UINT32_MAX : (uint32_t)instr_budget;

        // A step runs one instruction per sprint, after any stall slots
        // carried into it.  Longer sprints cannot be counted in instructions:
        // at a fractional effective CPI one cycle holds several, and a
        // PowerPC sprint folds its branches into no slot at all, except in
        // its last one.
        if (s->step_left != 0)
            instr_to_exec = (uint32_t)min_u64(instr_to_exec, (uint64_t)s->saved.io_stall_slots + 1);

        // The PC the debugger last saw before this sprint (below)
        uint32_t probe_pc = 0;

        // Single-step when the debugger is active, unless the core probes
        // inside a sprint of the planned length (run_sprint_probed)
        bool single_step = debugger_active && !cpu->run_sprint_probed;
        if (single_step) {
            instr_to_exec = 1;
            // The probes run after each instruction, at the PC about to
            // execute.  A pending interrupt is taken at the sprint's entry,
            // so the handler's first instruction executed before any probe
            // saw its address: a breakpoint or PC logpoint there almost
            // never fired.  Take the interrupt here and, when it
            // moved the PC, probe the handler's entry before it runs.
            const cpu_debug_if_t *dif = system_cpu_debug_if();
            uint32_t pc_before = dif ? dif->get_pc(dif->ctx) : 0;
            cpu->poll_interrupt(cpu->ctx);
            if (dif && dif->get_pc(dif->ctx) != pc_before && (debug_note_pc(false), debug_break_and_trace())) {
                remaining_cycles = 0;
                if (s->running)
                    s->stop_reason = SCHED_STOP_BREAKPOINT;
                s->running = false;
                break;
            }
            probe_pc = dif ? dif->get_pc(dif->ctx) : 0;
        }

        // Execute sprint — expose burndown pointer and CPI for I/O penalty mechanism
        s->sprint_total = instr_to_exec;
        s->sprint_burndown = instr_to_exec;
        g_sprint_io.burndown = &s->sprint_burndown;
        g_sprint_io.cpi_x256 = s->cpi_eff_x256;
        g_sprint_io.phantom_instructions = 0;
        g_sprint_io.unrun_slots = 0;
        // Sprint timebase for E-synchronized penalties: mid-sprint "now" =
        // base cycles + (slots consumed x effective CPI + carried fraction),
        // mirroring current_cpu_cycles (see memory_io_esync_penalty)
        g_sprint_io.base_cycles = s->saved.cpu_cycles;
        g_sprint_io.frac_x256 = s->cycle_frac_x256;
        g_sprint_io.total_slots = instr_to_exec;
        g_sprint_io.esync_period_x256 = s->esync_period_x256;
        // The penalty remainder lives in the scheduler; the sprint runs on its alias.
        g_sprint_io.penalty_remainder = s->saved.io_penalty_remainder;
        // A stall carried over from the previous sprint comes first: the CPU
        // is still waiting on that bus cycle.
        uint32_t owed = min_u32(s->saved.io_stall_slots, s->sprint_burndown);
        s->saved.io_stall_slots -= owed;
        s->sprint_burndown -= owed;
        g_sprint_io.phantom_instructions = owed;
        g_sprint_io.stall_owed = s->saved.io_stall_slots;
        // A stall owed by an earlier access can take the whole sprint: the
        // CPU is still waiting on that bus cycle and runs nothing this time.
        bool cpu_ran = s->sprint_burndown != 0;
        sched_probe_t probe = SCHED_PROBE_DUE;
        if (cpu_ran && debugger_active && cpu->run_sprint_probed)
            probe = cpu->run_sprint_probed(cpu->ctx, &s->sprint_burndown);
        else if (cpu_ran)
            cpu->run_sprint(cpu->ctx, &s->sprint_burndown);
        s->saved.io_stall_slots = g_sprint_io.stall_owed;
        s->saved.io_penalty_remainder = g_sprint_io.penalty_remainder;
        g_sprint_io.burndown = NULL; // no longer valid outside sprint

        // Account for executed instructions and cycles.
        // sprint_total includes both real instructions and phantom instructions
        // (burned by I/O penalties).  Phantom instructions represent bus stall
        // time: (real + phantom) * CPI = real_cycles + penalty_cycles.
        // Slots the sprint planned but never ran come off it: an exception,
        // a STOP or a trace step ended it early (memory_end_sprint).  They
        // are not time the CPU spent, so neither the clock nor the
        // instruction count advances for them; a CPU left stopped sleeps to
        // the next event on the idle path above.  Booking the whole plan
        // instead froze the CPU at the faulting instruction until whatever
        // event came next -- the length of the stall set by how far away
        // that event happened to be (scheduler.md §3.4.4).
        uint32_t unrun = min_u32(g_sprint_io.unrun_slots, s->sprint_total);
        g_sprint_io.unrun_slots = 0;
        uint32_t executed_slots = s->sprint_total - unrun;
        uint32_t phantom = g_sprint_io.phantom_instructions;
        g_sprint_io.phantom_instructions = 0;
        s->sprint_total = 0;
        // The PowerPC cores take an instruction's slot after running it, so a
        // stall or a reschedule inside a step's one instruction leaves none
        // to take.  The instruction ran: it gets its slot, and a stall that
        // took it is owed one slot more.
        if (s->step_left != 0 && cpu_ran && unrun == 0 && executed_slots == phantom) {
            if (phantom > owed) {
                phantom--;
                s->saved.io_stall_slots++;
            } else {
                executed_slots++;
            }
        }
        // Fixed-point x256: whole cycles advance the clock, the sub-cycle
        // remainder carries in scheduler state so nothing is ever dropped —
        // cycle-timestamped events and the peripheral divisors observe an
        // exact integer cycle timeline at every effective CPI.
        uint64_t advance_x256 = (uint64_t)executed_slots * s->cpi_eff_x256 + s->cycle_frac_x256;
        uint64_t executed_cycles = advance_x256 >> 8; // 64-bit: a sprint may plan up to UINT32_MAX slots
        s->cycle_frac_x256 = (uint32_t)(advance_x256 & 0xFF);

        // Overshoot check.  The sprint can only run what it planned
        // (reconcile_sprint and an early end shrink it, nothing grows it) --
        // that is the bound that matters, so it is checked on the slots
        // themselves.  The plan is at most one instruction (the round-up of a
        // sub-instruction remainder, or a debugger single-step) past the
        // clamped cycle budget, so cycles overshoot by under one effective CPI.
        GS_ASSERTF(executed_slots <= instr_to_exec, "sprint ran %u slots, planned %u", executed_slots, instr_to_exec);
        if (s->cpu_events != NULL) {
            GS_ASSERT(executed_cycles <= cycles_to_execute + max_overshoot_cycles(s));
        }

        s->saved.total_instructions += (executed_slots > phantom) ? (executed_slots - phantom) : 0;
        // The final sprint can overshoot the remaining budget by under one
        // instruction — a fractional effective CPI makes this routine, but it
        // already happened at integer CPI whenever a STOP'd-CPU advance (raw
        // event-delta cycles) left the budget a non-multiple of CPI and the
        // tail needed the min-1-instruction bump. Saturate: the frame ends
        // having overshot by <1 instruction. (Before the x256 change this
        // subtraction wrapped the unsigned budget, silently running the
        // "frame" on to the next stop event with no VBL injection — visible
        // as an A/UX timing-phase shift when fixed; see se30-aux3-boot.)
        remaining_cycles = (executed_cycles < remaining_cycles) ? remaining_cycles - executed_cycles : 0;
        s->saved.cpu_cycles += executed_cycles;

        // Verify event queue integrity after advancing cycles.  Relaxed by
        // one instruction: the sprint may have overshot a due event by part
        // of one, and that event has not fired yet.
        if (s->cpu_events != NULL) {
            GS_ASSERT(s->cpu_events->timestamp + max_overshoot_cycles(s) >= s->saved.cpu_cycles);
        }

        // Fire any events that are now due.  This comes BEFORE the debugger
        // probe, not after it: a breakpoint stop leaves the loop, and an
        // event the instruction just ran past (one-instruction overshoot,
        // allowed above) would otherwise stay queued behind cpu_cycles --
        // a stopped machine with a head event in the past, which every
        // strict check below and the next run's entry check reject.
        // It is also the state the next instruction runs in, so a breakpoint
        // condition or a logpoint message sees what the CPU will see.
        process_event_queue(s, s->saved.cpu_cycles);
        // (A sprint its probe stopped reports the breakpoint, below)
        if (cpu_ran && probe != SCHED_PROBE_STOP)
            step_note_instruction(s);

        // Strict now, not relaxed as above: process_event_queue fires every
        // event due at or before cpu_cycles -- including any a callback or a
        // periodic re-arm queued at or before it -- so whatever is left is
        // in the future, and a callback cannot have scheduled into the past.
        if (s->cpu_events != NULL)
            GS_ASSERT(s->cpu_events->timestamp >= s->saved.cpu_cycles);

        // The debugger's probe of the instruction at the PC.  Only when an
        // instruction may have run or the PC moved: an iteration spent
        // burning owed stall slots executed nothing, and probing the
        // instruction at the PC again ran its breakpoint condition and PC
        // logpoints once more per stall slot.  It was probed before the
        // stall, and runs once the stall is over.  Nor when a probed sprint
        // ended on its own probe of it.  Without probes, a watchpoint that
        // fired inside the sprint (which it ended) still stops the machine
        // here.
        bool debug_stop;
        if (probe != SCHED_PROBE_DUE) {
            debug_stop = probe == SCHED_PROBE_STOP;
        } else if (debugger_active) {
            const cpu_debug_if_t *dif = single_step ? system_cpu_debug_if() : NULL;
            debug_stop = (cpu_ran || (dif && dif->get_pc(dif->ctx) != probe_pc)) && debug_break_and_trace();
        } else {
            debug_stop = debug_take_watch_hit(debugger);
        }
        if (debug_stop) {
            remaining_cycles = 0;
            if (s->running)
                s->stop_reason = SCHED_STOP_BREAKPOINT;
            s->running = false;
            break;
        }

        if (!s->running) {
            reconcile_sprint(s);
            break;
        }
    }
    if (sleep_t0 >= 0) // the budget ran out asleep
        s->sleep_host_ms += host_time_ms() - sleep_t0;

    GS_ASSERT(s->sprint_burndown <= s->sprint_total);
    if (s->cpu_events != NULL)
        GS_ASSERT(s->cpu_events->timestamp >= s->saved.cpu_cycles);

    CHECK_INVARIANTS(s);
}

// Run one VBL frame-unit: pulse the VBL line then run exactly one VBL period.
// The atomic step every target's run loop is built from (see the header).  The
// caller decides how many frame-units to run and at what pace; this just does
// one.  The run clamps to the next event, so a run_stop_event or a breakpoint
// inside the period stops the frame early (running goes false), and the
// caller's loop sees it.
//
// A frame stopped early is RESUMED by the next call, not restarted: the VBL
// line is pulsed once per VBL period of *emulated* time, never once per call.
// Pulsing per call is what a run loop naturally does when every frame runs to
// completion, but `scheduler.run N` (small N), a breakpoint and a daemon
// client sending mid-run all end a frame early — and re-pulsing then hands the
// guest a 60 Hz tick it never earned (1000-instruction steps would run guest
// time ~600x fast, perturbing exactly the timing-sensitive guest code an
// instruction-stepped debug session is trying to observe).
// frame_cycles_left carries the unfinished remainder.
void scheduler_run_frame(struct scheduler *restrict s, const host_pacing_t *pacing) {
    GS_ASSERT(s != NULL);
    scheduler_apply_pacing(s, pacing);

    if (s->saved.frame_cycles_left == 0) {
        pulse_fire(&s->frame, 0);
        // Open a new frame: one VBL period's worth of whole instructions at
        // the effective CPI, converted back to cycles, so a frame that runs
        // to completion consumes exactly that instruction budget's cycles.
        uint64_t frame_instructions =
            (uint64_t)(MAC_VBL_PERIOD * (double)s->frequency * 256.0 / (double)s->cpi_eff_x256);
        s->saved.frame_cycles_left = (frame_instructions * s->cpi_eff_x256) >> 8;
        if (s->saved.frame_cycles_left == 0)
            s->saved.frame_cycles_left = 1; // degenerate config: still make progress
    }

    // Cycles back to instructions, rounding up so the budget never falls short
    // of the remainder (a resumed tail may overshoot by under one instruction).
    uint64_t instructions = ((s->saved.frame_cycles_left << 8) + s->cpi_eff_x256 - 1) / s->cpi_eff_x256;

    uint64_t before = scheduler_cpu_cycles(s);
    s->in_frame = true;
    scheduler_run_instructions(s, instructions);
    s->in_frame = false;
    uint64_t advanced = scheduler_cpu_cycles(s) - before;

    s->saved.frame_cycles_left = (advanced < s->saved.frame_cycles_left) ? s->saved.frame_cycles_left - advanced : 0;
    // The frame-unit's whole budget ran: the screen is the one just before
    // the next retrace (a frame cut short calls nothing until it completes)
    if (s->saved.frame_cycles_left == 0) {
        screen_frame_done();
        if (s_frame_hook)
            s_frame_hook();
    }
    close_mode_if_stopped(s);
}

// The paced main loop's host-timing state, fresh: no accumulated debt, no
// per-frame cost known yet (the first tick measures it), the loop period
// seeded at 60 Hz.  Init and every mode switch, so burst-shaped estimates
// from one mode never leak into the first ticks of another.
static void host_timing_reset(struct scheduler *s) {
    s->vbl_acc_error = 0.0;
    s->host_secs_per_vbl = NAN;
    s->host_secs_per_loop = HOST_LOOP_PERIOD_SEED;
    s->turbo_ratio = NAN;
}

// What one host tick earned: the frame-units to run, and -- under paced or
// accelerated pacing -- whether the accumulator says the host is *behind*
// real time (a capped burst that still left a further whole frame-unit
// owed), which is the governor's cue.
typedef struct {
    int vbls;
    bool behind;
} tick_budget_t;

// Turbo: as many VBLs as fit in TURBO_HOST_HEADROOM of the host loop period.
// host_secs_per_vbl starts NAN (and is re-NAN'd on checkpoint restore and
// mode switch); guard the first tick explicitly -- a float->int conversion
// of NaN is undefined behaviour.  With a turbo slice set (the run loop
// re-enters at once), fill the slice instead.
static tick_budget_t turbo_tick_budget(const struct scheduler *s) {
    tick_budget_t b = {1, false};
    if (isnan(s->host_secs_per_vbl) || s->host_secs_per_vbl <= 0.0)
        b.vbls = 1;
    else if (s_turbo_slice_secs > 0.0)
        b.vbls = (int)(s_turbo_slice_secs / s->host_secs_per_vbl);
    else
        b.vbls = (int)(s->host_secs_per_loop * TURBO_HOST_HEADROOM / s->host_secs_per_vbl);
    if (b.vbls < 1)
        b.vbls = 1;
    return b;
}

// Paced and accelerated: the wall-clock accumulator earns one frame-unit per
// accumulated VBL period.  At a ~60 Hz host this is 1 per tick in steady
// state (one repeat/skip every ~7 s of oscillator drift); on 59.94/75/120/144
// Hz and VRR displays the long-term rate converges to 60.147 Hz exactly.
// Accelerated shares the accumulator by design: it differs from paced only
// in the effective CPI *inside* each frame-unit, never in how many
// frame-units a host tick earns -- that is what keeps its timebase
// (VBL/VIA/sound) locked to real time.
static tick_budget_t paced_tick_budget(struct scheduler *s, double current_period) {
    tick_budget_t b = {0, false};
    s->vbl_acc_error += current_period;
    if (s->vbl_acc_error >= MAC_VBL_PERIOD) {
        b.vbls = (int)(s->vbl_acc_error / MAC_VBL_PERIOD);
        if (b.vbls > PACED_MAX_CATCHUP)
            b.vbls = PACED_MAX_CATCHUP;
        s->vbl_acc_error -= b.vbls * MAC_VBL_PERIOD;
        // Behind real time: the capped burst left more than the saturated
        // debt owed, i.e. this tick the host fell a further whole frame-unit
        // behind.  Under overload the host's tick comes late and the
        // accumulator pins at the cap.  (A steady owed remainder below that
        // is a constant lag the host is holding, not a growing one: not a
        // cue.)
        b.behind = s->vbl_acc_error >= (PACED_MAX_CATCHUP + 1) * MAC_VBL_PERIOD;
        // Saturate the debt a sustained-slow host can accumulate: the
        // emulator lags real time by at most one capped burst instead of
        // banking unbounded catch-up work (the death spiral).
        if (s->vbl_acc_error > PACED_MAX_CATCHUP * MAC_VBL_PERIOD)
            s->vbl_acc_error = PACED_MAX_CATCHUP * MAC_VBL_PERIOD;
    }
    return b;
}

// Main loop iteration for real-time emulation with VBL-based timing
void scheduler_main_loop(config_t *restrict config, double now_msecs, const host_pacing_t *pacing) {
    GS_ASSERT(config != NULL);
    GS_ASSERT(system_scheduler() != NULL);

    struct scheduler *s = system_scheduler();
    scheduler_apply_pacing(s, pacing);

    CHECK_INVARIANTS(s);
    GS_ASSERT(!isnan(s->vbl_acc_error));
    GS_ASSERT(!isnan(s->previous_time));
    GS_ASSERT(now_msecs >= 0.0 && !isnan(now_msecs));

    // Convert milliseconds to seconds
    double now = now_msecs / 1000.0;

    double current_period = now - s->previous_time;

    // Skip if too much time has elapsed (e.g. tab was backgrounded)
    if (current_period > 1.0) {
        s->previous_time = now;
        return;
    }

    // Exponentially weighted moving average of loop period
    s->host_secs_per_loop = s->host_secs_per_loop * (1.0 - HOST_EWMA_ALPHA) + current_period * HOST_EWMA_ALPHA;
    GS_ASSERT(!isnan(s->host_secs_per_loop));

    s->previous_time = now;
    tick_budget_t budget =
        (s->pacing.mode == schedule_unthrottled) ? turbo_tick_budget(s) : paced_tick_budget(s, current_period);
    GS_ASSERT(!isnan(s->vbl_acc_error));

    now = host_time_ms() / 1000.0; // seconds

    // Execute the VBL frame-units the host clock earned this tick.  Each is
    // the frame tick + one-VBL-period run (scheduler_run_frame) — the same unit the
    // headless pump runs, so the guest execution sequence is identical across
    // targets; only how many units a single host tick batches differs.
    crumb_tick_begin((uint32_t)budget.vbls, s->host_secs_per_vbl * 1e6, s->host_secs_per_loop * 1e6,
                     (uint32_t)s->pacing.mode);
    int executed_vbls = 0;
    for (int i = 0; i < budget.vbls; i++) {
        scheduler_run_frame(s, pacing);
        executed_vbls++;
        crumb_after_vbl(config, scheduler_instr_count(s));
        if (!s->running)
            break;
    }

    // Update smoothed host-seconds-per-VBL estimate
    double delta = host_time_ms() / 1000.0 - now;
    if (executed_vbls > 0) {
        s->perf_ticks++;
        s->perf_vbls += (uint64_t)executed_vbls;
        if ((uint32_t)budget.vbls > s->perf_vbls_max)
            s->perf_vbls_max = (uint32_t)budget.vbls;
        s->perf_behind += budget.behind;
        s->perf_run_ms += delta * 1000.0;
        if (delta * 1000.0 > s->perf_run_ms_max)
            s->perf_run_ms_max = delta * 1000.0;
    }
    int denom = executed_vbls > 0 ? executed_vbls : 1;
    // A frame a breakpoint or a pause cut short says nothing about what a whole
    // one costs: taken as one, it would have the next turbo tick run hundreds.
    if (!s->running)
        return;
    if (isnan(s->host_secs_per_vbl))
        s->host_secs_per_vbl = delta / denom;
    else
        s->host_secs_per_vbl = s->host_secs_per_vbl * (1.0 - HOST_EWMA_ALPHA) + (delta * HOST_EWMA_ALPHA) / denom;

    // Turbo's achieved speed: the emulated time this tick ran over the host
    // time since the last one -- what a tick buys against real time, which
    // is what the speed figure means in a mode whose clock is not held to
    // it.  Smoothed, and announced when the quantized figure moves.
    if (s->pacing.mode == schedule_unthrottled && executed_vbls > 0 && current_period > 0.0) {
        double ratio = executed_vbls * MAC_VBL_PERIOD / current_period;
        if (isnan(s->turbo_ratio))
            s->turbo_ratio = ratio;
        else
            s->turbo_ratio += TURBO_RATIO_ALPHA * (ratio - s->turbo_ratio);
        if (scheduler_effective_speed_x256(s) != s->speed_reported_x256)
            scheduler_announce_speed(s);
    }

    // Adaptive governor: paced and accelerated with speed = auto learn the
    // host's headroom from the measured per-frame emulation cost. Evaluated
    // only on ticks that actually ran frame-units (no new cost sample
    // otherwise) — and never on the headless path, which doesn't come
    // through this loop.  Whether the host keeps up comes from the paced
    // accumulator (behind = a capped burst still left frame-units owed); the
    // measurement is the frame loop's own cost, on purpose: a slow host
    // *tick* (a busy page, a throttled tab) is debt the accumulator catches
    // up, not load a slower guest CPU would relieve, and the cost is what
    // tells the two apart.
    if (governor_active(&s->pacing) && executed_vbls > 0) {
        host_pacing_t gov_pacing = s->pacing;
        if (still_in_boot_rom(s)) {
            // A key held: the ROMs look for the startup chords a counted wait
            // after they start the keyboard, which polls by the clock
            uint32_t rom_max = system_keyboard_key_held() ? SPEED_X256_ONE : boot_rom_speed_max_x256(s);
            if (gov_pacing.max_speed_x256 > rom_max)
                gov_pacing.max_speed_x256 = rom_max;
            // A ROM that measures its clock: the first tick does not drop to
            // the pacing's floor, and a slow host falls behind instead
            if (s->rom_measures_clock)
                gov_pacing.min_speed_x256 = SPEED_X256_ONE;
        }
        if (governor_tick(&s->governor, &gov_pacing, delta / denom, current_period, budget.behind,
                          platform_audio_ring_fill()))
            scheduler_update_cpi_eff(s); // the rung stepped: new effective CPI, between sprints
    }
}

// The scheduler's node in the machine's tree (see the header).
struct object *scheduler_object(struct scheduler *s) {
    return s ? s->object : NULL;
}
