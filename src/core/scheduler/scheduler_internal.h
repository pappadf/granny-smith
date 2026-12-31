// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// scheduler_internal.h
// The scheduler's private state, shared by its translation units only:
// scheduler.c (the event queue, the sprint loop, the main loop, pacing),
// scheduler_class.c (the scheduler / pacing object-model nodes) and
// governor.c (the adaptive speed governor the struct embeds).  Nothing
// outside src/core/scheduler/ includes this -- struct scheduler is opaque
// everywhere else.

#ifndef SCHEDULER_INTERNAL_H
#define SCHEDULER_INTERNAL_H

#include "governor.h"
#include "line.h"
#include "scheduler.h"
#include "value.h"

#include <stdbool.h>
#include <stdint.h>

struct object;

// A single scheduled event in the priority queue
struct event {
    event_t *next;
    uint64_t timestamp;
    struct event_type *type; // dispatched as type->callback(type->source, data)
    uint64_t data;
    // A repeating event re-arms itself inside the scheduler, at
    // timestamp + interval -- from the time it was SCHEDULED, not from the
    // time it was dispatched, so a periodic cannot drift.  `interval` is in
    // CPU cycles, whichever unit the caller armed with.
    uint64_t interval_cycles;
    bool periodic;
};

// A registered event type (the handle sched_event_t points at): its source,
// callback and event name, the name for checkpointing (the source's own name
// is its object's path: scheduler_set_source_key)
struct event_type {
    void *source;
    char event_name[64];
    event_callback_t callback;
    bool saved; // a checkpoint carries its pending events (false: host-side, never saved)
};
typedef struct event_type event_type_t;

// The checkpointed part of the scheduler: guest-visible plain data, saved and
// restored as one block (scheduler_checkpoint / scheduler_init).  A nested
// struct, so the save size is a type's size rather than an offsetof() cut
// through a longer struct -- adding a field here changes the checkpoint
// format, and the static assert below makes that a deliberate act.
struct scheduler_saved {
    uint64_t cpu_cycles; // authoritative cycle counter, updated at sprint boundaries

    // Per-machine cycles-per-instruction constant — guest-visible, identical
    // in every pacing mode (one guest timeline)
    uint32_t cpi;

    // I/O wait-state time not yet burned as a phantom instruction, x256
    // cycles (under one effective CPI).  Guest-visible timing state, so it is
    // checkpointed; zero on a new machine.  g_sprint_io.penalty_remainder is its
    // sprint-time alias: copied in at sprint start, out at sprint end.
    uint32_t io_penalty_remainder;

    // Whole stall slots an I/O access still owes: its wait states ran past
    // the end of the sprint it started in (an event fell inside the stall).
    // They are burned first in the next sprint.  Guest-visible timing state,
    // checkpointed with the remainder.
    uint32_t io_stall_slots;

    // Cycles still owed to the VBL frame-unit in progress (0 = no frame open,
    // so the next scheduler_run_frame starts one by pulsing the VBL line).
    // The VBL is a 60 Hz tick of emulated time, so where the machine stands in
    // its frame is guest-visible: checkpointed, and a restore resumes the
    // frame it was saved in rather than pulsing the VBL early.
    uint64_t frame_cycles_left;

    // Instructions executed since power-on (scheduler.instr_count): the
    // machine's own count, so a restore carries it rather than estimating
    // it from cycles, which time spent accelerated would skew.
    uint64_t total_instructions;
};

// The on-disk size of the block above (40 bytes on every target: uint64_t
// aligns the same on x86-64, aarch64 and wasm32).  Changing it breaks
// every existing checkpoint, so it is a conscious edit here, not a side
// effect of a new field.
_Static_assert(sizeof(struct scheduler_saved) == 40, "scheduler checkpoint block changed size");

// Core scheduler state
struct scheduler {
    // Guest-visible plain data: the checkpointed block.  Anything
    // host-relative or re-derivable stays out of it, the same reason
    // cpi_eff_x256 is not in it.
    struct scheduler_saved saved;
    // Whether the scheduler is running.  Not machine state: a restore leaves
    // the scheduler stopped, and the caller of checkpoint.load decides.
    bool running;
    // What saved events name their sources by (scheduler_set_source_key).
    scheduler_source_key_fn source_key;
    void *source_key_ctx;
    // Sources that are no object's data, each with the object whose events
    // they are (scheduler_set_source_object)
    // (grown as registered: no fixed cap to overflow silently)
    struct sched_source_object {
        const void *source;
        struct object *object;
    } *source_objects;
    int n_source_objects, cap_source_objects;

    // These four are the pacing governor's wall-clock smoothing: host state,
    // kept outside the checkpointed block so two processes saving identical
    // guest state produce identical files.
    double previous_time; // previous time in seconds
    // While the machine's blocks load (scheduler_freeze_queue): no load and no
    // restore step may post or cancel an event, because the queue is the
    // scheduler's own block, loaded into the empty queue the build left.
    bool queue_frozen;
    // While an event's callback runs (process_event_queue): the cycle it was
    // due at, which a handler re-arms from (scheduler_event_deadline) instead
    // of the dispatch time, which a sprint may have overshot.
    bool dispatching;
    uint64_t dispatch_deadline;

    double vbl_acc_error; // accumulated VBL timing error (seconds)
    double host_secs_per_vbl; // smoothed host seconds per VBL
    double host_secs_per_loop; // smoothed host seconds per main loop iteration
    // Turbo's achieved speed: emulated seconds per host second, smoothed
    // (NAN until the first tick measures it; host_timing_reset).  The speed
    // figure for a mode whose CPU multiplier is 1 but whose clock outruns
    // real time (scheduler_effective_speed_x256).
    double turbo_ratio;

    // The perf line's interval counters (scheduler_perf_take); host state,
    // not checkpointed
    uint64_t perf_ticks, perf_vbls, perf_behind;
    uint32_t perf_vbls_max;
    double perf_run_ms, perf_run_ms_max;

    // Event type registry for checkpointing: each type is its own allocation,
    // so a handle stays put while the table is compacted (and the table grows
    // as types are registered)
    event_type_t **event_types;
    int num_event_types, cap_event_types;
    sched_event_t ev_run_stop; // the run's instruction budget (unsaved)
    // The frame tick: fired once per VBL frame-unit (scheduler_run_frame),
    // received by the board that turns it into its 60.15 Hz interrupt and
    // its cards' VBLs (connected in the family's connect).
    pulse_t frame;

    // The host's pacing this machine currently runs under, as last handed to
    // scheduler_apply_pacing by the run step.  Host policy, never machine
    // state: not checkpointed, and a new or restored machine starts from the
    // host's setting.
    host_pacing_t pacing;

    // Effective CPI, x256 fixed point: cpi << 8 in paced/unthrottled, lowered
    // (never raised) in accelerated mode. Derived by scheduler_update_cpi_eff
    // from (pacing, cpi, governor rung); deliberately outside the saved block
    // so it is never checkpointed — restore re-derives it.
    uint32_t cpi_eff_x256;
    // Sub-cycle remainder of sprint cycle accounting, 0..255 (x256 fractional
    // cycles). Carried across sprints so cycles advanced stay exact integers
    // and nothing is dropped; reset on mode/CPI/speed changes and on restore.
    uint32_t cycle_frac_x256;

    // The adaptive speed governor (governor.h) -- live controller state,
    // never checkpointed: it picks the speed rung behind cpi_eff_x256 when
    // the pacing's speed is auto.
    governor_t governor;
    // The boot ROM is running: from power-on or a reset until the guest's
    // first disk read.  The governor stays within what the ROM's timing loops
    // can count (boot_rom_speed_max_x256) and, on a machine that measures its
    // own clock, at or above 1x.  Live state, never checkpointed.
    bool in_boot_rom;
    bool speed_changed; // the governor was put back mid-sprint: re-derive the effective CPI before the next one
    bool rom_measures_clock; // scheduler_set_rom_measures_clock
    bool boot_reads_known; // boot_reads holds a sample
    uint64_t boot_reads; // the drives' read count while in_boot_rom

    // The step in progress (scheduler_step).  Live run-loop state, so never
    // checkpointed: a step runs to its end inside one call.
    uint64_t step_left; // instructions still to run, 0 when none is in progress
    uint64_t step_sleep_cycles; // how long its CPU has been asleep, 0 while awake

    // Sprint execution counters
    uint32_t sprint_total; // instructions planned for current sprint
    uint32_t sprint_burndown; // instructions remaining in current sprint

    // The mode: who started the current run and why it stopped.  Live
    // run-loop state, so never checkpointed; a
    // restored machine starts stopped, with no mode open.  `mode_open` is
    // set by open_mode and cleared by scheduler_run_frame when it
    // sees `running` down, which is where the mode_ended event goes out --
    // once per mode, whichever path dropped `running`.
    uint32_t run_owner;
    uint32_t mode_seq; // id of the current mode, counted from 1
    sched_stop_reason_t stop_reason;
    bool mode_open;
    bool mode_bounded; // the mode has an instruction budget
    uint32_t speed_reported_x256; // the last effective speed announced (speed event)
    // Host wall time, in ms, spent fast-forwarding a stopped CPU (STOP, PPC
    // doze/nap) to its next event: run time that retired no instructions.
    // A host-side meter (the page's MIPS figure counts awake time only), so
    // never checkpointed.
    double sleep_host_ms;
    bool in_frame; // inside scheduler_run_frame: a stop there is reported at its end

    // Pointers last
    sched_cpu_if_t cpu; // the main-CPU seam (copied at init; ctx outlives us)
    event_t *cpu_events; // priority queue sorted by timestamp

    uint32_t frequency;
    // The VIA E-clock period in CPU cycles x256, derived from `frequency`;
    // the sprint publishes it as g_sprint_io.esync_period_x256.
    uint32_t esync_period_x256;

    // Object-tree binding — lifetime tied to scheduler_init / scheduler_delete.
    struct object *object;
};

// The accelerated-mode speed multiplier (x256) in force: the pinned setting,
// else the governor's rung, clamped to the user cap.
uint32_t scheduler_current_speed_x256(struct scheduler *s);

// Total events dispatched since process start (scheduler.events_fired).
extern uint64_t g_sched_events_fired;

// Create the `scheduler` node for `s` (machine.scheduler)
// (scheduler_class.c); NULL if the object could not be made.
struct object *scheduler_object_new(struct object *node, struct scheduler *s);
// Detach and free a node made by scheduler_object_new (NULL is a no-op).
void scheduler_object_delete(struct object *obj);

// --- The host's pacing (pacing.c) -------------------------------------------
// One owner for reading, validating and writing the setting: the `pacing`
// node applies a write to the running machine (system_scheduler),
// the scheduler.* mirrors to their own.  `attr` names the attribute in the
// error an out-of-range write returns; `s` may be NULL (no machine to apply
// to).  pacing_write_mode takes `in` over and frees it.
#define PACING_NUM_MODES 3
extern const char *const pacing_mode_names[]; // paced, accelerated, turbo, NULL
value_t pacing_read_mode(const char *attr);
value_t pacing_read_min_speed(void);
value_t pacing_read_max_speed(void);
value_t pacing_write_mode(scheduler_t *s, const char *attr, value_t in);
value_t pacing_write_speed(scheduler_t *s, const char *attr, double multiplier);
value_t pacing_write_min_speed(scheduler_t *s, const char *attr, double multiplier);
value_t pacing_write_max_speed(scheduler_t *s, const char *attr, double multiplier);

#endif // SCHEDULER_INTERNAL_H
