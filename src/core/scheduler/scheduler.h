// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// scheduler.h
// Public interface for event scheduling and timing.

#ifndef SCHEDULE_H
#define SCHEDULE_H

// === Includes ===
#include "checkpoint.h"
#include "common.h"
#include "cpu.h"

// === Forward Declarations ===
struct config;
typedef struct config config_t;

// === Type Definitions ===

struct event;
typedef struct event event_t;

typedef void (*event_callback_t)(void *source, uint64_t data);

// An event type: what registering (source, event name, callback) returns.
// The owner keeps the handle in its state and posts, cancels and asks about
// its events through it, so no scheduling call searches a table.  Valid until
// scheduler_forget_source(source) or the scheduler's deletion.
struct event_type;
typedef struct event_type *sched_event_t;

#define NS_PER_SEC 1000000000ULL

// The Macintosh vertical-blanking rate: 60.15 Hz, the tick that paces Ticks,
// the Time Manager and every VBL task, on every machine from the 128K to the
// PowerPC models.  It is ONE number, so it lives in one place -- display
// producers that raise their own frame event were each carrying a private
// nanosecond literal derived from it (Civic 16625103, DAFB 16625000, the
// latter 103 ns short per frame), which is three chances to disagree about a
// constant.  A card whose timing registers give a real refresh
// rate should derive the period from THOSE and not use this; this is the
// rate of the machine's own retrace.
#define MAC_VBL_FREQUENCY 60.15
#define MAC_VBL_PERIOD    (1.0 / MAC_VBL_FREQUENCY) // seconds
#define MAC_VBL_PERIOD_NS 16625103ULL // = 1e9 / 60.15, truncated

// Three pacing modes (see docs/internals/core/scheduler/scheduler.md §3.8,
// docs/internals/core/scheduler/timing.md):
//   schedule_paced       — wall-clock accumulator; the guest tracks real time
//                          (web2 default)
//   schedule_unthrottled — as many frame-units as the host allows ("turbo")
//   schedule_accelerated — paced timebase (VBL/VIA/sound stay real-time) with
//                          a lowered *effective* CPI, so the CPU retires more
//                          instructions per frame-unit — "the same Mac with a
//                          CPU accelerator card"; scheduler.speed picks the
//                          multiplier (1x..8x)
// Pacing only affects how many frame-units a host tick batches, and -- on a
// host that cannot emulate one frame-unit per VBL period -- how many
// instructions each one holds: paced and accelerated share one speed
// governor that RAISES the effective CPI when the host falls behind, so the
// guest's clock, timers and sound stay on real time and only its CPU gets
// slower (a slower Mac, not a slow-motion one).  Its range is the mode's:
// paced min_speed..1x, accelerated min_speed..max_speed; turbo is not
// governed, nothing there is aligned to the host clock.  With min_speed at
// 1x (and no accelerated speed) the guest's execution timeline is a pure
// function of the frame-unit count: CPI is a per-machine constant and never
// depends on the mode.  Governed time deliberately gives that up (it is
// excluded from budget-pinned tests): the cycle timebase stays real-time,
// but instructions per frame-unit scale with the speed in force.
enum schedule_mode { schedule_paced, schedule_unthrottled, schedule_accelerated };

// Bounds for the speed multiplier, x256 fixed point.  1x = authentic.  The
// governor may go down to SPEED_X256_MIN (0.25x) on an overloaded host -- below
// that the machine is unusable anyway, and the floor bounds how far
// instruction-timed guest code (TimeDBRA-derived busy-waits) can drift; the
// 8x cap bounds the same drift on fast hosts.  A pinned speed is 1x..8x: the
// floor is the governor's alone.
#define SPEED_X256_MIN 64
#define SPEED_X256_ONE 256
#define SPEED_X256_MAX (8 * 256)
// scheduler.speed == 0 means "auto": the adaptive governor picks the speed.
#define SPEED_X256_AUTO 0

// Pacing: how the HOST runs the guest timeline -- the mode, the pinned
// accelerated speed (SPEED_X256_AUTO lets the governor pick) and the floor
// and cap on the governor.  Host policy: it lives in the platform's run loop
// (em_main, the headless daemon), outlives every machine and is never in a
// checkpoint.  It reaches a machine only as an argument of the scheduler's
// run step, so a new or restored machine simply runs under whatever the host
// says.
typedef struct host_pacing {
    enum schedule_mode mode;
    uint32_t speed_x256; // pinned accelerated multiplier, or SPEED_X256_AUTO
    uint32_t min_speed_x256; // floor the governor may slow to on an overloaded host (1x = never)
    uint32_t max_speed_x256; // cap on the accelerated multiplier
} host_pacing_t;

// The host's pacing as a process starts: paced, governor auto, 0.25x..8x.
#define HOST_PACING_DEFAULT                                                                                            \
    ((host_pacing_t){.mode = schedule_paced,                                                                           \
                     .speed_x256 = SPEED_X256_AUTO,                                                                    \
                     .min_speed_x256 = SPEED_X256_MIN,                                                                 \
                     .max_speed_x256 = SPEED_X256_MAX})

// The platform's pacing setting (its run loop owns the one instance).  A weak
// default serves a build with no run loop (the unit suites).  The `pacing`
// node and its scheduler.* mirrors read and write it (pacing.c).
host_pacing_t *platform_pacing(void);

// The root `pacing` object: the host's setting, there with or without a
// machine (registered at shell start, like `checkpoint`).
void pacing_init(void);

// Set the pinned accelerated speed (0 = auto: the adaptive governor picks,
// bounded by the floor and the cap; otherwise clamped to 1x..8x), the
// governor's floor (clamped to 0.25x..1x; 1x disables slowing down) or the
// cap (clamped to 1x..8x) of a pacing setting.  Turbo uses none of them and
// always runs the authentic CPI.  The governor needs the paced main loop's
// host-timing signal, so headless runs are never governed: headless
// accelerated runs pin a speed.
void host_pacing_set_speed(host_pacing_t *p, double multiplier);
void host_pacing_set_min_speed(host_pacing_t *p, double multiplier);
void host_pacing_set_max_speed(host_pacing_t *p, double multiplier);

struct scheduler;
typedef struct scheduler scheduler_t;

// How a probed sprint ended (sched_cpu_if_t.run_sprint_probed), which tells the
// scheduler what is left to do about the instruction at the PC.
typedef enum {
    SCHED_PROBE_DUE, // not probed yet: the scheduler probes it once the due events have fired
    SCHED_PROBE_DONE, // probed already, and the machine runs on
    SCHED_PROBE_STOP, // probed already, and a breakpoint stops the machine there
} sched_probe_t;

// What the scheduler needs from "the main CPU" — the seam that lets a future
// main-CPU architecture replace the 68K without touching the scheduler.  The
// CPU attaches it (scheduler_attach_cpu), which copies it; the ctx is detached
// before the core is freed.
typedef struct sched_cpu_if {
    void *ctx; // the core instance
    void (*run_sprint)(void *ctx, uint32_t *instructions); // burn-down sprint
    bool (*is_stopped)(void *ctx); // halted awaiting an interrupt
    void (*poll_interrupt)(void *ctx); // service a now-eligible interrupt
    // The sprint while the debugger needs probes (debug_active): the same
    // sprint as run_sprint, slot for slot, with a probe before each
    // instruction an instrument may fire at (debug_probe_site).  Both main
    // cores have it.  NULL for a core that cannot probe inside a sprint: the
    // scheduler then cuts them to one instruction and probes in between.
    sched_probe_t (*run_sprint_probed)(void *ctx, uint32_t *instructions);
} sched_cpu_if_t;

// The 68K adapter for the seam (implemented in cpu.c).
sched_cpu_if_t cpu_sched_if(struct cpu *cpu);

// === Lifecycle (Constructor / Destructor / Checkpoint) ===

// Create a scheduler with an empty queue and no CPU.  A machine's scheduler is
// built before its main CPU, whose construct attaches itself and registers
// its event types (the PowerPC decrementer).
struct scheduler *scheduler_init(struct object *node);

// The main CPU the scheduler runs: `cpu` is copied, and every entry but
// run_sprint_probed must be non-NULL; NULL detaches it (the core is being destroyed).  Nothing runs
// before a CPU is attached.
void scheduler_attach_cpu(struct scheduler *s, const sched_cpu_if_t *cpu);

// What a saved event names its source by: the path of the object whose state
// `source` is, written into `buf` (false: none -- an event of a saved type
// whose source is no object's fails the save).
typedef bool (*scheduler_source_key_fn)(void *ctx, void *source, char *buf, size_t size);

// Key saved events by their source's object (the machine's tree,
// machine_source_key).
void scheduler_set_source_key(struct scheduler *s, scheduler_source_key_fn fn, void *ctx);

// Say that `source`'s events are `object`'s, for a source that is not the
// data of any object (a chip a card's object wraps): a saved event names its
// source by that object's path.
struct object;
void scheduler_set_source_object(struct scheduler *s, const void *source, struct object *object);

// The path of the object whose state the event type `ev` is an event of
// (false, buf "": none).
bool scheduler_event_source(struct scheduler *s, sched_event_t ev, char *buf, size_t size);
// Load a saved scheduler over one as built (scheduler_checkpoint's block).
// Whether a saved scheduler block is one scheduler_load can read (object_life_t
// check): its counters in range and its queue's length bounded.  Each
// pending event is the fact ("<source path>", "event:<name>") counted, for
// the invariants of the sources' classes.
bool scheduler_check_block(checkpoint_t *cp, const char *path, check_facts_t *facts);

void scheduler_load(struct scheduler *s, checkpoint_t *checkpoint);

// Free all resources associated with a scheduler instance
void scheduler_delete(struct scheduler *s);

// Save the scheduler's block: its counters, then the event queue (the events
// of saved types).  scheduler_load reads both back.
void scheduler_checkpoint(struct scheduler *restrict s, checkpoint_t *checkpoint);

// The two halves of the block, for the unit suite: the queue alone.  A restore
// reads the queue once the whole machine is built, so every saved event's
// type is registered and binds as it is read, or the restore fails.
void scheduler_checkpoint_events(struct scheduler *restrict s, checkpoint_t *checkpoint);
void scheduler_restore_events(struct scheduler *restrict s, checkpoint_t *checkpoint);

// While a restored machine's blocks load, the queue is the scheduler's block:
// no load and no restore step posts or cancels an event (an assertion; a
// release build logs it).  system_create freezes it around the loads.
void scheduler_freeze_queue(struct scheduler *s, bool frozen);

// === Operations ===

// Event management

// Whether an event of type `ev` is pending (false for a NULL handle).  A
// linear walk of the queue -- O(n), deliberately: the queue is a handful of
// entries deep, so no index is kept.  Fine for "arm unless already armed"
// checks; keep it off per-instruction paths.
bool has_event(struct scheduler *restrict s, sched_event_t ev);
// How many events of type `ev` are queued (read-only: the consistency pass's
// invariants, consistency.h).
int scheduler_count_events(const struct scheduler *s, sched_event_t ev);

// When the last event of type `ev` still queued is due, in emulated
// nanoseconds (the scheduler_time_ns clock); 0 if none is queued.  See the
// definition for why keyboard.type wants this rather than a shadow copy of
// the same instant.
double scheduler_last_event_ns(struct scheduler *restrict s, sched_event_t ev);

// Move every queued event of type `ev` `ns` nanoseconds later, keeping their
// order and spacing.  keyboard.type uses it to hold its remaining
// transitions back while the keyboard still has an unread report.
void scheduler_delay_events(struct scheduler *restrict s, sched_event_t ev, uint64_t ns);

// Arm an event to fire after `cycles` CPU cycles or `ns` nanoseconds.  Exactly
// one of the two must be non-zero; a delay in ns is converted to cycles at the
// machine's clock (truncating, except that a sub-cycle delay rounds up to one
// cycle).  `ev` is the handle scheduler_new_event_type returned.
//
// An optional SIXTH argument makes the event periodic: it re-arms itself
// inside the scheduler at timestamp + the interval it was armed with, until
// something cancels it.
//
//     scheduler_new_cpu_event(s, dev->ev_tick, 0, 0, ns);        // one-shot
//     scheduler_new_cpu_event(s, dev->ev_tick, 0, 0, ns, true);  // every ns
//
// There is no separate periodic API, deliberately.  The
// units question is already answered here -- a scheduler_periodic_arm() would
// have to duplicate the cycles/ns handling or pick one and be wrong for half
// its callers -- and cancellation is already answered too: remove_event() and
// scheduler_forget_source() cancel a periodic exactly as they cancel a
// one-shot, so a repeating event adds no second lifetime to get wrong.
//
// The interval is the initial delay, and the next deadline is computed from
// the SCHEDULED time rather than from the dispatch time, so a periodic does
// not drift -- which a handler re-arming itself from "now" does.
//
// A handler MAY cancel its own event: the next occurrence is inserted before
// the callback runs, so remove_event() from inside the handler finds it.
event_t *scheduler_new_cpu_event_ex(struct scheduler *s, sched_event_t ev, uint64_t data, uint64_t cycles, uint64_t ns,
                                    bool periodic);

#define SCHED_EV_SELECT_6(p1, p2, p3, p4, p5, p6, NAME, ...) NAME
#define SCHED_EV_PERIODIC(s, ev, d, cyc, ns, per)            scheduler_new_cpu_event_ex((s), (ev), (d), (cyc), (ns), (per))
#define SCHED_EV_ONESHOT(s, ev, d, cyc, ns)                  scheduler_new_cpu_event_ex((s), (ev), (d), (cyc), (ns), false)
#define scheduler_new_cpu_event(...)                         SCHED_EV_SELECT_6(__VA_ARGS__, SCHED_EV_PERIODIC, SCHED_EV_ONESHOT)(__VA_ARGS__)

// Re-arming from the deadline.  An event fires when the sprint that reaches
// it ends, up to one instruction late; scheduler_new_cpu_event dates a new
// event from that overshot "now", so a handler that re-arms itself with it
// adds the overshoot to every period.  A handler whose period is not
// constant (a 6522 free-running T1 whose latch the guest rewrites, a sound
// chip whose sample period carries a fraction) re-arms from the cycle its
// event was due at instead:
//
//     uint64_t due = scheduler_event_deadline(s);
//     scheduler_new_cpu_event_at(s, dev->ev_tick, 0, due + period_cycles);
//
// and keeps any sub-cycle remainder of the period itself.  Opt-in per device:
// a device that re-arms from "now" keeps its timing.
//
// The cycle the event now being dispatched was due at.  Valid only inside an
// event callback (asserted; elsewhere it answers the current cycle).
uint64_t scheduler_event_deadline(struct scheduler *s);
// Arm a one-shot event at absolute cycle `when` (the scheduler_cpu_cycles
// clock).  A `when` already past fires at the next dispatch.
event_t *scheduler_new_cpu_event_at(struct scheduler *s, sched_event_t ev, uint64_t data, uint64_t when);
// The cycle the earliest queued event of type `ev` is due at, in *when; false
// when none is queued.  A device whose registers must show an expiry already
// due when the guest reads or writes them (the access lands between the due
// cycle and the end of the sprint that reaches it) catches up with it: it
// cancels the event and runs the expiry itself, dated from this cycle.
bool scheduler_event_due(const struct scheduler *s, sched_event_t ev, uint64_t *when);
// The CPU clock in Hz (scheduler_set_frequency): what a device converts its
// own rate to cycles by when it keeps the remainder itself.
uint32_t scheduler_frequency(const struct scheduler *s);

// Drop every queued event and the event-type registration held for `source`.
// One call per destructor, keyed on the object alone, so the cleanup cannot be
// half-done the way N-callbacks-N-remove_event calls repeatedly was.  Call it
// from any *_delete that owns a scheduler-visible object, before free().
//
// DESTRUCTORS ONLY.  It also frees the event TYPES, so the handles a device
// still alive keeps would dangle.  To cancel one
// pending thing on a live device -- scsi_cancel_drq_service, phase_free,
// sym53c8xx_chip_reset -- use remove_event, which leaves the registration
// standing.  (Learned the hard way: routing scsi_cancel_drq_service through
// here broke iici-format-hd on the first integration run.)
void scheduler_forget_source(struct scheduler *restrict s, void *source);

// Counts, for tests and introspection: queued events, and registered event
// types.  The scheduler object nodes will want both; scheduler_forget_source
// is untestable without them, since `struct scheduler` is opaque.
int scheduler_pending_events(const struct scheduler *s);
// Whether the queue is empty, as a build leaves it: a construct, connect or
// load posts nothing; the timers a device runs from power-on are armed by its
// power_on.  An event pending is logged by name and asserted, `when` saying
// at what point (false: not empty).
bool scheduler_queue_idle(const struct scheduler *s, const char *when);
int scheduler_pending_device_events(const struct scheduler *s);
int scheduler_event_type_count(const struct scheduler *s);
// The registered type `i` (0 .. scheduler_event_type_count - 1), its name and
// its saved bit: what the build's consistency pass checks each type's class
// table against.
sched_event_t scheduler_event_type_at(const struct scheduler *s, int i);
const char *scheduler_event_type_name(sched_event_t ev);
bool scheduler_event_type_saved(sched_event_t ev);

// Cancel every pending event of type `ev`
void remove_event(struct scheduler *restrict s, sched_event_t ev);

// Cancel the pending events of type `ev` that carry this data value
void remove_event_by_data(struct scheduler *restrict s, sched_event_t ev, uint64_t data);

// Register an event type: (source, event name), dispatched as
// callback(source, data).  Returns the handle the owner keeps in its state
// and schedules through.  A saved event names its source by the path of the
// object whose state `source` is (scheduler_set_source_key), so no source has
// a name of its own.  Registered in construct.
sched_event_t scheduler_new_event_type(struct scheduler *s, void *source, const char *event_name,
                                       event_callback_t callback);
// Register an event type a checkpoint never carries: a run's stop, a
// debugger aid, a host-side timer.  Its pending events are left out of a
// save, and a checkpoint that holds one is refused.
sched_event_t scheduler_new_unsaved_event_type(struct scheduler *s, void *source, const char *event_name,
                                               event_callback_t callback);

// Time and cycle queries

// Returns the current cpu_cycles including in-progress sprint execution.  A
// real function, not a header inline: struct scheduler is opaque outside the
// scheduler, and unit suites substitute their own definition.
uint64_t scheduler_cpu_cycles(struct scheduler *restrict s);
// Host wall time, in ms, the run loop has spent advancing a stopped CPU
// (STOP, PowerPC doze/nap) to its next event since this scheduler was built
// or restored: run time that retired no instructions.  0 for NULL.
double scheduler_sleep_host_ms(struct scheduler *s);

// Get current emulated time in nanoseconds
double scheduler_time_ns(struct scheduler *restrict s);

// Execution control

// Main loop iteration for real-time emulation with VBL-based timing.  The
// WASM/web2 RAF entry point: maps elapsed host time onto whole VBL frame-units
// and runs them via scheduler_run_frame(), under the host's `pacing`.
void scheduler_main_loop(config_t *restrict config, double now_msecs, const host_pacing_t *pacing);

// Turbo's slice: host seconds of emulation one scheduler_main_loop call
// fills in unthrottled mode.  0 (the default) keeps the frame-locked rule
// (TURBO_HOST_HEADROOM of the host loop period), for a run loop that shares
// its thread or its frame with other work.  A run loop that re-enters at
// once after each call (web2's core thread in turbo) sets a fixed slice, so
// the thread emulates nearly all of the time.
void scheduler_set_turbo_slice(double secs);

// The frame tick: a pulse fired at the start of every VBL frame-unit
// (scheduler_run_frame).  The board connects it, in its family's connect, to
// what turns it into the machine's 60.15 Hz interrupt.  Unconnected (a unit
// suite), nothing happens.
struct pulse;
struct pulse *scheduler_frame(struct scheduler *s);

// Run one VBL frame-unit: fire the frame tick (scheduler_frame) then run
// exactly one VBL period of emulated time.  This is the atomic unit shared by
// every target's run loop — web2's scheduler_main_loop() calls it once per
// host-clock VBL, the headless pump calls it once per synthetic tick — so the
// guest sees an identical [VBL, run-period, VBL, run-period, …] sequence on all
// targets, differing only in how fast the host issues the ticks.
// A frame cut short (instruction budget, breakpoint, daemon client input) is
// resumed by the next call rather than restarted, so the VBL line is pulsed
// once per VBL period of emulated time however finely the caller steps.
// `pacing` is the host's setting the frame runs under (scheduler_apply_pacing).
void scheduler_run_frame(struct scheduler *restrict s, const host_pacing_t *pacing);

// Called at the end of scheduler_run_frame when it completed a frame-unit
// (its whole cycle budget ran: a frame cut short calls nothing, the call
// that finishes it does).  One hook for the process, so the scheduler does
// not depend on its user: the screen recorder (record.h) counts frame-units
// with it.  NULL removes it.
typedef void (*scheduler_frame_hook_t)(void);
void scheduler_set_frame_hook(scheduler_frame_hook_t hook);

// Run under the host's `pacing` from now on: re-derives the effective CPI and
// resets the governor and pacing estimators when it differs from what the
// scheduler last ran under.  Every run step calls it; so do the scheduler.*
// pacing setters, so a change shows at once.
void scheduler_apply_pacing(struct scheduler *restrict s, const host_pacing_t *pacing);

// How many times the original's instructions the CPU runs in a cycle of
// emulated time, x256: 256 at the authentic CPI (turbo included).
uint32_t scheduler_cpu_speed_x256(const struct scheduler *s);

// Run the scheduler for a specified number of instructions
void scheduler_run_instructions(struct scheduler *restrict s, uint64_t n);

// Why a run ended.  A mode (a run started by scheduler_run_with_budget
// or scheduler_step) carries the reason it stopped and whose it was; scheduler_run_frame
// reports both in a mode_ended event (event.h) at the point where
// `running` drops.
typedef enum sched_stop_reason {
    SCHED_STOP_NONE = 0, // still running, or never ran
    SCHED_STOP_BUDGET, // the instruction budget ran out
    SCHED_STOP_BREAKPOINT, // the debugger broke in (breakpoint, trace, watch)
    SCHED_STOP_REQUEST, // scheduler.stop, a client's stop, a signal
    SCHED_STOP_CANCELLED, // the owner's job was cancelled
    SCHED_STOP_ASSERT, // a failed assertion halted the machine
    SCHED_STOP_ASLEEP, // a step gave up on a CPU that nothing wakes
} sched_stop_reason_t;

const char *sched_stop_reason_name(sched_stop_reason_t reason);

// Stop the scheduler immediately, halting CPU execution (reason: request)
void scheduler_stop(struct scheduler *restrict s);

// scheduler_stop with the reason the mode_ended event will carry.
void scheduler_stop_reason(struct scheduler *restrict s, sched_stop_reason_t reason);

// Stops only a mode owned by `owner` (0: any owner).  Returns whether it
// stopped anything -- a client's stop must not end another's run.
bool scheduler_stop_owned(struct scheduler *restrict s, uint32_t owner);

// Whether the last run ended because it was asked to (a pause, the machine
// switching itself off), not at a budget, a breakpoint or an assert.
bool scheduler_stopped_by_request(const struct scheduler *s);

// The client that started the current (or last) mode, 0 for none.
uint32_t scheduler_run_owner(struct scheduler *restrict s);

// The id of the current (or last) mode, counted from 1; 0 before any.
uint32_t scheduler_mode_id(struct scheduler *restrict s);

// Whether the current mode has an instruction budget (it ends by itself).
// A job waits for a bounded mode it started; an unbounded run returns at
// once -- there is nothing to wait for.
bool scheduler_mode_bounded(struct scheduler *restrict s);

// Start running with a stop scheduled after `instructions` more instructions
// (0 = until stopped).  scheduler_run_frame does the executing: the
// platform's loop for scheduler.run N.  The budget is a stretch of guest time,
// N instruction slots long: bus wait states use slots up, and at a fractional
// effective CPI (accelerated) its end rounds to a whole cycle.
// Returns false if the count overflows.  On a machine that switched itself
// off it starts nothing, says so, and returns true: the run ends at once.
bool scheduler_run_with_budget(struct scheduler *s, uint64_t instructions);

// Run exactly `instructions` instructions, whatever the effective CPI and the
// wait states, and return stopped, with the reason (debug.step N).  Runs
// frame-units, so VBLs pulse and events fire as in any run.  An instruction
// that faults counts; so does a PowerPC branch, which a run folds into no
// time: stepped, it takes a slot.  Fewer run when a breakpoint or a stop ends
// the step, or when the CPU sleeps and nothing wakes it (SCHED_STOP_ASLEEP).
// SCHED_STOP_NONE for a zero count, and on a machine that switched itself off.
sched_stop_reason_t scheduler_step(struct scheduler *s, uint64_t instructions, const host_pacing_t *pacing);

// Check if the scheduler is currently running
bool scheduler_is_running(struct scheduler *restrict s);

// The one parser of a pacing-mode name, for scheduler.mode and headless
// --speed alike: "paced", "accelerated", "turbo".  False for anything else.
bool scheduler_mode_from_string(const char *name, enum schedule_mode *out);

// How fast the machine runs against the original right now, x256 fixed point
// (256 = 1x): the CPU multiplier in paced (the governor's pick, at most 1x)
// and accelerated (pinned or governed), where the clock is held to real
// time; the measured emulated-to-host time ratio in unthrottled, where the
// multiplier is 1 and the clock outruns it (1x until measured).  Announced
// on change as the speed event.  Divide by 256.0 for the display value.
uint32_t scheduler_effective_speed_x256(struct scheduler *restrict s);

// The run loop's figures for the perf line (log.perf_every): what the host
// ticks gave the guest since the last call, and the estimates the next
// tick's budget comes from.  The interval counters restart at each call.
typedef struct {
    const char *mode; // "paced", "turbo", "accelerated"
    uint64_t ticks; // host ticks that ran frame-units
    uint64_t vbls; // frame-units run
    uint32_t vbls_max; // most frame-units one tick was given
    uint64_t behind; // paced ticks that ended still owing frame-units
    double run_ms, run_ms_max; // host time running them (total, longest tick)
    double host_ms_per_vbl, host_ms_per_loop; // smoothed estimates
    double speed; // the effective speed multiple
    double turbo_ratio; // turbo: emulated over host seconds (NAN before a tick)
    int governor_rung; // the pacing governor's rung
} scheduler_perf_t;
void scheduler_perf_take(struct scheduler *s, scheduler_perf_t *out);

// Emit the speed event for the current effective speed, whether or not it
// changed.  The install step calls it, so the page hears the new machine's
// speed after machine_replacing whatever its build announced.
void scheduler_announce_speed(struct scheduler *s);

// Set the CPU clock frequency in Hz (e.g. 7833600 for Plus, 15667200 for SE/30)
void scheduler_set_frequency(struct scheduler *restrict s, uint32_t frequency_hz);

// Set the E-clock period the E-synchronized I/O penalty aligns to, in CPU
// cycles.  scheduler_set_frequency derives it from the Macintosh's 783.36 kHz
// E; a machine whose E is a fixed divider of its CPU clock (the Lisa: the
// 68000's own E, CPU/10) sets it here, after scheduler_set_frequency.
void scheduler_set_esync_divider(struct scheduler *restrict s, uint32_t cpu_cycles_per_e);

// Set the per-machine cycles-per-instruction constant. Guest-visible (it sets
// how many instructions the guest retires per emulated frame) and identical
// in every pacing mode — one guest timeline.
void scheduler_set_cpi(struct scheduler *restrict s, uint32_t cpi);

// This machine's ROM derives the model from its own measurement of the CPU
// clock (the PDM ROM's HWInit), so while the boot ROM runs the governor's
// floor is 1x: a sub-1x rung would be measured as a slower CPU.  NULL is a
// no-op.
void scheduler_set_rom_measures_clock(struct scheduler *s);

// The machine was reset (the /RESET net: a guest restart, a reset, a power
// cycle): the boot ROM runs again.  The governor goes back to 1x and is held
// to a speed the ROM's timing loops can count until the guest reads a disk
// (scheduler.md 3.1.3).  A pinned speed and turbo are untouched.
void scheduler_reset(struct scheduler *s);

// Get the total number of CPU instructions executed so far
uint64_t cpu_instr_count(void);
// The same count for one scheduler (0 for NULL).
uint64_t scheduler_instr_count(struct scheduler *s);

// Reconcile sprint counters (called from IRQ handlers to stabilize accounting).
// NULL (a machine without its scheduler yet) is a no-op.
void cpu_reschedule(struct scheduler *s);

// The scheduler's node, machine.scheduler (its checkpoint part is keyed by
// the node's path).
struct object;
struct object *scheduler_object(struct scheduler *s);

// The scheduler as the build engine makes it (machine_build.h): built before
// the machine's main CPU, which attaches itself (scheduler_attach_cpu), at the
// model's clock and CPI (0: the default).  Its construct sets cfg->scheduler.
typedef struct scheduler_params {
    uint32_t frequency;
    uint32_t cpi;
} scheduler_params_t;
struct class_desc;
extern const struct class_desc scheduler_class;

// === The sprint channel to the memory slow paths and the CPU ===
//
// // The running sprint's state shared with the slow paths: the one channel
// between the scheduler, which owns its contents -- it sets them up at each
// sprint's start and harvests them at its end -- and the memory slow paths
// and CPU exception paths that charge the sprint from inside it.  Nothing
// outside a sprint may rely on it (burndown is NULL there).  The storage is
// in scheduler.c.
//
// I/O cycle penalty: tracks extra bus wait-state cycles for I/O accesses.
// Penalty cycles are converted to phantom instructions that burn sprint burndown,
// causing I/O-heavy sprints to end sooner and keeping event timing accurate.
// The CPI is the scheduler's *effective* CPI in x256 fixed point (cpi << 8
// unless accelerated mode lowered it), so penalties convert at the same rate
// the sprint accounts cycles. cpi_x256 == 0 disables the mechanism.
typedef struct sprint_io {
    uint32_t *burndown; // points to the scheduler's sprint_burndown during a sprint, else NULL
    uint32_t cpi_x256; // effective CPI for conversion, x256 (0 = disabled)
    uint32_t penalty_remainder; // sprint-time alias of the scheduler's io_penalty_remainder (x256 cycles)
    uint32_t phantom_instructions; // phantom instructions consumed this sprint
    uint32_t stall_owed; // sprint-time alias of the scheduler's io_stall_slots
    // Slots the running sprint planned but will not spend: something ended it
    // at this instruction boundary (an exception, a STOP, a trace step).  The
    // scheduler takes them off the sprint, so neither the clock nor the
    // instruction count advances for them -- time the CPU did not run.
    uint32_t unrun_slots;
    // E-sync timebase (see "VIA E-clock synchronization" below)
    uint64_t base_cycles; // scheduler cpu_cycles at sprint start
    uint32_t frac_x256; // sub-cycle remainder at sprint start (x256)
    uint32_t total_slots; // sprint slot budget at sprint start
    uint32_t esync_period_x256; // E period in CPU cycles x256 (0 = unset)
} sprint_io_t;

extern sprint_io_t g_sprint_io;

// End the running sprint at the current instruction boundary.  Always this,
// never a bare `*instructions = 0`: the bare store left the slots in the
// sprint's plan, so the scheduler advanced the clock and counted instructions
// all the way to the next event while the CPU did nothing -- a stall as long
// as the gap to whatever event came next.
static inline void memory_end_sprint(uint32_t *instructions) {
    if (instructions) {
        g_sprint_io.unrun_slots += *instructions;
        *instructions = 0;
    }
}

// End the running sprint once the instruction in flight has completed, from
// inside it.  `in_flight` is how many slots that instruction has yet to take
// off the burndown (cpu_debug_if_t.in_flight_slots).
static inline void memory_end_sprint_after(uint32_t *instructions, uint32_t in_flight) {
    if (instructions && *instructions > in_flight) {
        g_sprint_io.unrun_slots += *instructions - in_flight;
        *instructions = in_flight;
    }
}

// --- VIA E-clock synchronization --------------------------------------------
//
// 6522 VIA accesses are synchronized to the 783.360 kHz E clock on real
// hardware: an access completes at the next E boundary, so back-to-back
// polling loops (`TST.B (VIA); DBF`) lock to one access per E period
// (1.2766 us) independent of CPU speed — the ROMs' pre-calibration timebase
// (1-E "pipelined" model, settled against a real IIsi chime recording).
// Ranges flagged `esync` charge this phase-accurate penalty instead of a
// fixed cycle count.  The timebase it needs is in g_sprint_io (base_cycles,
// frac_x256, total_slots, esync_period_x256).

// Pure math: cycles from `now_cycles` to the next E boundary, in (0, E].
// Fixed-point x256 grid keeps the boundary sequence exact for non-integer
// cycles-per-E machines (25 MHz -> 31.91 cycles). Rounds UP to whole cycles
// so an access always lands on/just past its boundary — never before it
// (round-to-nearest could yield 0 and let two accesses share a boundary);
// the overshoot self-corrects because every access re-aims at the absolute
// grid, keeping the long-run rate exact. Deterministic.
static inline uint32_t memory_esync_penalty_cycles(uint64_t now_cycles, uint32_t period_x256) {
    uint32_t phase_x256 = (uint32_t)((now_cycles << 8) % period_x256);
    uint32_t pen_x256 = period_x256 - phase_x256; // (0, period]
    return (pen_x256 + 255) >> 8; // ceil to whole cycles
}

// Largest penalty one access may charge, in cycles (see memory_io_penalty).
#define MEMORY_IO_PENALTY_MAX ((UINT32_MAX >> 8) - 0x10000u)

// Apply an I/O bus cycle penalty (extra_cycles beyond the CPI baseline).
// Called from machine I/O dispatchers (e.g. SE/30) in the slow path only.
// The remainder accumulates x256 cycles so fractional effective CPIs
// (accelerated mode) convert without losing sub-slot penalty time.
static inline void memory_io_penalty(uint32_t extra_cycles) {
    if (__builtin_expect(g_sprint_io.cpi_x256 == 0, 0))
        return; // penalties disabled
    if (__builtin_expect(g_sprint_io.burndown == NULL, 0))
        return; // outside a sprint (an inspection access): never touches guest timing
    // Saturate so the x256 shift and the add stay inside 32 bits (the
    // remainder is already under one CPI, < 2^16).  Real penalties are tens
    // of cycles; the cap is ~16M.
    if (__builtin_expect(extra_cycles > MEMORY_IO_PENALTY_MAX, 0))
        extra_cycles = MEMORY_IO_PENALTY_MAX;
    g_sprint_io.penalty_remainder += extra_cycles << 8; // whole cycles onto the x256 grid
    uint32_t burn = g_sprint_io.penalty_remainder / g_sprint_io.cpi_x256;
    if (__builtin_expect(burn > 0, 1)) {
        g_sprint_io.penalty_remainder -= burn * g_sprint_io.cpi_x256;
        uint32_t *bp = g_sprint_io.burndown;
        // A stall longer than what is left of the sprint runs on past the
        // sprint's end (the event there fires on time, the CPU is still
        // stalled): the slots past it are owed to the next sprint, not lost.
        uint32_t take = (*bp > burn) ? burn : *bp;
        g_sprint_io.phantom_instructions += take;
        g_sprint_io.stall_owed += burn - take;
        *bp -= take;
    }
}

// Charge an E-synchronized access: stall until the next E boundary.
// "Now" is reconstructed from sprint progress (slots consumed x effective CPI
// plus the sprint's carried sub-cycle fraction, on top of the base cycles —
// mirroring the scheduler's current_cpu_cycles); earlier penalties in the
// same sprint have already burned slots, so consecutive E-synced accesses see
// advancing time and lock to the boundary grid. Sub-CPI phase jitter (< one
// CPI slot) is inherent to the slot quantization and irrelevant against the
// >=20-cycle E period; the long-run rate is exact.
static inline void memory_io_esync_penalty(void) {
    if (__builtin_expect(g_sprint_io.cpi_x256 == 0, 0) || g_sprint_io.esync_period_x256 == 0)
        return; // penalties disabled / E grid not configured
    uint64_t now = g_sprint_io.base_cycles;
    uint32_t *bp = g_sprint_io.burndown;
    if (bp) {
        // Slots given back by an early sprint end are not time (as in
        // current_cpu_cycles)
        uint32_t used = g_sprint_io.total_slots - *bp;
        used -= g_sprint_io.unrun_slots < used ? g_sprint_io.unrun_slots : used;
        now += ((uint64_t)used * g_sprint_io.cpi_x256 + g_sprint_io.frac_x256) >> 8;
    }
    memory_io_penalty(memory_esync_penalty_cycles(now, g_sprint_io.esync_period_x256));
}

#endif // SCHEDULE_H
