# Scheduler: Cycle and Time Bookkeeping

This document describes the internal timing model of the Granny Smith scheduler in detail:
how emulated time advances, how CPU execution is organized into sprints, how events are
queued and fired, and how the various counters stay consistent with each other.

The source lives in [src/core/scheduler/scheduler.c](../../../../src/core/scheduler/scheduler.c) and
[src/core/scheduler/scheduler.h](../../../../src/core/scheduler/scheduler.h); the adaptive speed
governor (§3.1.3) is its own module,
[governor.c](../../../../src/core/scheduler/governor.c) /
[governor.h](../../../../src/core/scheduler/governor.h), which the scheduler embeds and
feeds; the host's pacing setting (§3.8) and the root `pacing` node are
[pacing.c](../../../../src/core/scheduler/pacing.c); the private state shared with
those and the object-model glue
([scheduler_class.c](../../../../src/core/scheduler/scheduler_class.c): the
`machine.scheduler` node) is in
[scheduler_internal.h](../../../../src/core/scheduler/scheduler_internal.h).

---

## 1. Responsibilities & design

The scheduler is the heartbeat of the emulator. It has four jobs:

1. **Advance emulated CPU time** by running the CPU for bursts of instructions (we call
   these bursts *sprints*).
2. **Fire timed events** (VBLs, VIA T1/T2 underflows, SCC/SCSI completions, audio DMA
   refills, etc.) at exactly the cycle count they were scheduled for.
3. **Keep bookkeeping consistent** — at any moment, code anywhere in the emulator can ask
   "what's the current cycle count?" or "how many instructions have run?" and get a
   correct answer, even in the middle of executing an instruction.
4. **Pace execution to the platform's needs.** The WASM target advances guest time at
   the host's render rhythm so the emulated Mac feels real (~60 VBL/s of host time);
   the headless target ignores host time entirely and runs as fast as possible with
   VBLs scheduled as ordinary cycle-driven events. See §3.8.

### 1.1 Mental model in one picture

```
Emulated CPU time (cycles) -->
    |           |                 |         |            |
    ev(A)       ev(B)             ev(C)     ev(D)       ev(E)
    │           │                 │         │            │
    ├── sprint ─┤                 │         │            │
                ├──── sprint ─────┤         │            │
                                  ├─sprint──┤            │
                                            ├─── sprint ─┤
```

Time flows left to right. Events (`ev(A)`..`ev(E)`) sit at fixed cycle timestamps. Each
sprint runs CPU instructions up to — but not past — the next event, then the event fires,
then a new sprint is planned. **Sprints exist to serve events, not the other way around.**

### 1.2 Common misconceptions (read this first)

These are myths that repeatedly show up in discussions of the scheduler. Every one is
**false**:

- **"Sprints are time quanta, so events fire with sprint-length jitter."**
  No. The sprint length for every iteration is computed as
  `min(remaining_budget, cycles_to_next_event)`. If an event is 37 cycles away, the
  sprint executes roughly 37/CPI instructions and stops *at* the event. Events fire at
  the exact cycle they were scheduled for, up to a bounded "instruction atomicity
  overshoot" of at most `CPI - 1` cycles (see §3.6).

- **"Interrupts have to wait until the current sprint naturally ends before the CPU
  sees them."**
  No. When a device changes the IRQ line it calls `cpu_reschedule()`, which sets
  `sprint_burndown = 0` (see §3.2.3). The CPU decoder's inner loop
  (`while (*instructions > 0)`) exits at the next instruction boundary, the sprint
  finalizes, and the next iteration of the sprint loop calls `cpu_run_sprint` again —
  whose prologue runs `cpu_check_interrupt` and takes the exception
  (`m68k_sprint_enter`, [cpu_sprint.h](../../../../src/core/cpu/cpu_sprint.h)). End-to-end IRQ latency from line
  assertion to exception vector entry is therefore at most one instruction plus the
  sprint-boundary overhead. Sprints are *not* uninterruptible time quanta — any IRQ
  line change cuts the current sprint short.

  What is true: the CPU never takes an interrupt *mid-instruction*. Instruction
  atomicity still holds (§3.6). The 68000 itself samples IPL lines at instruction
  boundaries, so this matches real hardware.

- **"`cpu_cycles` is continuously updated as the CPU executes."**
  No. `s->cpu_cycles` is the **authoritative cycle counter at the last completed sprint
  boundary.** During a sprint it is deliberately stale. The "live" current time is
  derived on demand by `current_cpu_cycles(s)`, which adds in-sprint progress on top of
  `s->cpu_cycles`.

- **"A sprint always executes the full number of instructions it was set up with."**
  Usually yes, but an I/O access with bus wait states may deduct phantom instructions
  from `sprint_burndown` mid-flight, ending the sprint early. This is how the emulator
  keeps cycle accounting honest across slow I/O (see §3.4.2). An exception, a `STOP` or
  a trace step ends a sprint early too, and then the slots it did not run are handed
  back, not spent (§3.4.4).

- **"Adding an event that does nothing cannot change what the guest does."**
  True, and it must stay true: a sprint split at an extra event boundary has to land
  on exactly the same guest state as the unsplit one. Every way of ending a sprint
  early therefore goes through `memory_end_sprint()` (§3.4.4) and every stall that
  outlasts its sprint is carried (§3.4.2). When either rule was broken, A/UX's
  instruction count on a IIci moved by 25% with the presence of a no-op 11 ms event.

- **"Switching scheduler mode (paced/turbo) changes what the guest executes."**
  No. Those two modes are *pacing only* — they decide how many frame-units a host tick
  batches, never how many instructions a frame-unit contains. CPI is a per-machine
  constant independent of the mode, so `cpu_cycles`, the instruction count, and the
  guest's execution sequence are identical in both modes (and on both targets) for a
  given frame-unit count — see §3.7. The **`accelerated`** mode is the deliberate
  exception: it lowers the *effective* CPI so a frame-unit retires more instructions
  (§3.1.2), which is guest-visible by design — and why it is excluded from budget-pinned
  tests (§3.8.4). The other exception is a browser host that cannot emulate one
  frame-unit per VBL period: there the speed governor *raises* the effective CPI, in
  paced and accelerated alike, so the frame-units stay on real time with fewer
  instructions each (§3.1.3). `machine.scheduler.min_speed = 1` turns that off.

---

## 2. Key types & files

### 2.1 The scheduler struct

The entire scheduler state is encapsulated in one struct, opaque outside the scheduler
([scheduler_internal.h](../../../../src/core/scheduler/scheduler_internal.h)). Its
guest-visible plain data is a nested `struct scheduler_saved saved` — the block a
checkpoint writes and reads as a unit (§5). The fields that matter for timing:

```c
struct scheduler {
    struct scheduler_saved saved;    // checkpointed: cpu_cycles, cpi,
                                     //   io_penalty_remainder, io_stall_slots,
                                     //   frame_cycles_left, total_instructions
    uint32_t frequency;              // CPU clock in Hz
    host_pacing_t pacing;            // The host's pacing it runs under (mode, speed; not checkpointed)
    governor_t governor;             // The adaptive speed governor's live state (§3.1.3; not checkpointed)

    uint32_t cpi_eff_x256;           // Effective CPI, x256 (derived; not checkpointed)
    uint32_t cycle_frac_x256;        // Sub-cycle sprint remainder (transient)

    // saved.cpu_cycles: authoritative "now" at last sprint boundary
    // saved.total_instructions: instructions retired through last sprint boundary
    uint32_t sprint_total;           // Instructions planned for the current sprint
    uint32_t sprint_burndown;        // Instructions still to execute in this sprint

    event_t *cpu_events;             // Priority queue, sorted by timestamp

    // ...host-timing, checkpointing, and event-type registry elided...
};
```

The four bookkeeping counters — `cpu_cycles`, `total_instructions`, `sprint_total`,
`sprint_burndown` — together describe the exact state of emulated time. §3.2 explains how
they work in detail.

### 2.2 Events

An event is a pending firing of an event type at an absolute cycle timestamp
([scheduler_internal.h](../../../../src/core/scheduler/scheduler_internal.h)):

```c
struct event {
    event_t *next;                   // Linked-list pointer (singly linked)
    uint64_t timestamp;              // Absolute cycle count when event should fire
    struct event_type *type;         // dispatched as type->callback(type->source, data)
    uint64_t data;                   // Opaque payload passed to callback
    uint64_t interval_cycles;        // A periodic's interval (§3.3.2)
    bool periodic;
};

struct event_type {                  // what scheduler_new_event_type registers (§3.3)
    void *source;                    // Opaque owner pointer (e.g. the VIA)
    char event_name[64];
    event_callback_t callback;       // void (*)(void *source, uint64_t data)
    bool saved;                      // a checkpoint carries its pending events (§5.1)
};
```

The event queue `s->cpu_events` is a singly-linked list kept in **non-decreasing
timestamp order**. The head is the next event to fire.

---

## 3. Behaviour

### 3.1 Time base: cycles are ground truth

All timing in the emulator is ultimately measured in **CPU cycles** of the emulated
68000/68030. The clock frequency is per-machine (Mac Plus: 7,833,600 Hz; SE/30:
15,667,200 Hz) and stored in `s->frequency`. A delay given in nanoseconds is converted to
cycles when the event is armed, split so the multiply cannot overflow:

```c
cycles = (ns / NS_PER_SEC) * s->frequency + (ns % NS_PER_SEC) * s->frequency / NS_PER_SEC;
if (cycles == 0)
    cycles = 1;                              // a sub-cycle delay is one cycle, never "now"
```

Cycles are the source of truth. Instruction counts are derived from cycles using the
per-machine cycles-per-instruction (CPI) constant, and they are *not* cycle-perfect —
the emulator models "average" CPI, not per-opcode cycle timings.

#### 3.1.1 Cycles-per-instruction (CPI)

CPI is **one constant per machine**, a construction parameter of the scheduler
(`scheduler_params_t.cpi`, which the family's `children()` gives it and its
construct sets with `scheduler_set_cpi`), independent of the pacing mode:

| Machine family | CPI | Notes                                                        |
|----------------|-----|--------------------------------------------------------------|
| Plus (68000)   | 10  | Calibrated average for the 7.8336 MHz 68000 (real hardware ~0.7 MIPS; measured against MusicWorks 0.42, whose VBL-locked synthesis keeps up at CPI ≤ 11) |
| 020/030 machines (II/IIx/IIcx/SE30/IIci/IIsi/IIfx, …) | 4 | 4-clock bus cycle, 1-wait-state RAM (`m68k_board_core_children`) |
| 68040 machines | 1 | Nearest integer to the 040's ~1.3 clocks per instruction |
| Lisa / Mac XL  | 10  | The real machine's pace: video fetch owns every other memory slot, so each instruction takes whole 800 ns bus cycles (`LISA_CPI`) |
| PDM (601), Gossamer (750) | 1 | One instruction per clock |
| TNT / ANS (601/604) | 2 | A 601/604 under Mac OS sustains well under one instruction per clock (`TNT_CPI`) |

The default (no `scheduler_set_cpi` call) is 12
([scheduler.c](../../../../src/core/scheduler/scheduler.c)). The `machine.scheduler.cpi` attribute is
writable as a **debug override** (1..255); changing it mid-run alters the guest
timeline from that point on, so it is a tuning tool only.

**Key consequence:** because CPI is constant, the guest's execution sequence is a pure
function of the frame-unit count — in every pacing mode and on both targets. This is
the **one guest timeline** property (§3.7, §3.8.4).

#### 3.1.2 Effective CPI and the accelerated mode

The `accelerated` mode re-introduces a *faster-than-authentic* CPU as an
**explicit, opt-in mode** — the "CPU accelerator card" model: the machine keeps its real-time timebase
(VBL, VIA φ2, sound, SCC) while the CPU retires more instructions per frame-unit.

The mechanism is a **fractional effective CPI** (`cpi_eff_x256`, x256 fixed point),
derived as `authentic_cpi / speed` and used by all sprint sizing and cycle
accounting. The authentic CPI is the anchor: accelerated mode tunes *below* it
(faster), and the governor tunes *above* it (slower, down to `machine.scheduler.min_speed`)
when the host falls behind — the same mechanism in the other direction (§3.1.3). Why
tune CPI instead of `frequency`: every cycle-derived peripheral clock (VIA φ2 =
`cpu_cycles / freq_factor`, the Plus's 352-cycle sound scan, the SCC cycle fallback)
divides the **raw cycle count** by a fixed divisor. Holding the cycle rate constant
and tuning instructions-per-cycle keeps all of them real-time for free; changing the
frequency would require rescaling every divisor.

Sprint cycle accounting carries the sub-cycle remainder (`cycle_frac_x256`) in
scheduler state, so cycles advanced stay exact integers and nothing is dropped:
`current_cpu_cycles()` mid-sprint, the end-of-sprint bookkeeping, and the E-sync
penalty's reconstructed "now" all use the same `(slots × cpi_eff_x256 + frac) >> 8`
formula. With the authentic integer CPI (paced/turbo) the remainder is identically
zero and every code path is bit-identical to the pre-fractional arithmetic — pinned
budgets do not move.

`machine.scheduler.speed` picks the multiplier: **0 = auto** (the adaptive governor, the
default) or 1.0 .. 8.0 to pin a fixed multiplier. The mode, the *setting*, the
`machine.scheduler.min_speed` floor and the `machine.scheduler.max_speed` cap are **host** state
(`host_pacing_t`, owned by the platform's run loop — `em_main.c`, the headless
daemon — through `platform_pacing()`): they outlive every machine and are never
checkpointed. They reach a machine only as the argument of its run step
(`scheduler_run_frame`, `scheduler_main_loop`), which hands them to
`scheduler_apply_pacing`; the derived `cpi_eff_x256`, the remainder, and all governor
state are transient and re-derived/cleared on restore and whenever the pacing or the
CPI changes.

Because the VIA timers keep real time while the processor does not, a guest that
calibrates a delay loop against a timer sees a faster processor than its author
planned for. The A/UX 3.0.1 kernel has a 16-bit limit there and hangs at
"Launching…" from about 5.75× on a IIx and 4× on a IIci
([aux.md §5.8](../../../reference/os/aux.md#58-the-startup-delay-calibration-and-its-speed-limit)).
That is the guest's limit: cap `pacing.max_speed`, or run the boot `paced` or
`turbo`.

#### 3.1.3 The adaptive governor (speed = auto)

With `machine.scheduler.speed = 0`, a closed-loop governor picks the highest speed the
host can sustain *without missing the real-time deadline* — overrunning it stalls
the paced accumulator, which surfaces as audio underruns and stutter. It runs in
`paced` and `accelerated` alike (turbo aligns nothing to the host clock, so it is
not governed). The controller lives in
[governor.c](../../../../src/core/scheduler/governor.c): it sees only the pacing
settings, the host's per-frame cost and two pressure signals, and answers with a rung
on the speed ladder; the scheduler turns that rung into the effective CPI
(`scheduler_update_cpi_eff`) when a tick reports a step. Per paced main-loop tick that
executed frame-units, it:

1. **Measures** utilization `u = host seconds to emulate one frame-unit /
   MAC_VBL_PERIOD` (the same measurement the pacing EWMA already makes), clipped
   to 2.0 per sample (a sample past that says only "far over"), smoothed with an
   EWMA (α = 0.35 rising, 0.25 falling) so pressure registers quickly.
2. **AIMD on a quantized ladder** (eighths below 1×: 0.25×, 0.375×, 0.5×, 0.625×,
   0.75×, 0.875×; then 1×, 1.5×, 2×, 3×, 4×, 6×, 8× — every value exact in x256).
   **Down** once the host is *behind real time*: the paced accumulator (§3.8.3)
   hit its 4-frame burst cap and still had a further whole frame-unit owed after
   the burst (its debt is growing, not held) — on three consecutive governor
   ticks or for 0.25 s of consecutive host time (whichever comes first), and only
   while the frame loop's own smoothed utilization is above 0.5 (so the debt is
   the guest's cost, not a slow host tick) — or on the first such tick while that
   utilization is above 1.0, since a frame loop that alone does not fit is no
   hitch; or the optional audio ring has sat
   below half its target depth for 0.75 s (longer than a sound's start or end
   keeps it there). Then it drops in one step to the highest rung whose projected
   utilization is under the 0.85 target. **Up** only after a dwell at the current
   rung (2 s at and above 1×, 0.5 s below it), outside a 1 s post-back-off
   holdoff, with no pressure, the ring not draining, and the smoothed utilization
   under the 0.90 ceiling, and only as far as the utilization *projected at the
   rung climbed to* stays under the 0.85 target: below 1× that is one step to the
   highest fitting rung up to the authentic speed, above 1× one rung.
3. **Bounds**: floor = `machine.scheduler.min_speed` (default 0.25×; 1× keeps the guest at
   the authentic speed whatever the host does); ceiling = 1× in `paced` (the
   original's speed, never faster) and `machine.scheduler.max_speed` (default 8×) in
   `accelerated`.
4. **Start**: the ladder rests at 1× from every start (boot, restore, any pacing
   change), which is what the headless pump — no main loop, so no governor ticks —
   runs at. The first main-loop tick drops it to the floor, and the first 0.5 s
   dwell there shows what fits: a host that keeps up is at 1× after half a second,
   a host that cannot never ran 1× at all. Starting slow and climbing on evidence
   beats starting at 1× and relying on the back-off: at 1× the first catch-up
   bursts run before anything is known, and on an interpreter-only CPU that is the
   boot chime's first half second.
   The floor start is a fresh machine's only: a pacing change on a machine that
   has already run (a speed-mode click) resets the estimators but keeps 1× and
   slows only on measured pressure (`governor_reset_running`), so the click is
   not followed by half a second at 0.25×.
5. **The boot ROM**: ROMs time instruction-counted loops against timers that keep
   real time, and only so much speed fits. The 68K ROMs count the DBRA loops of a
   millisecond into 16-bit globals (`TimeDBRA`): 24,941 on a Quadra 700, so at 3×
   the count overflows, 0 is stored, and Mac OS divides by it (Sad Mac 0F/04, or
   the "divide by zero" bomb). The G3's ROM gives up on the Cuda after 15,000 polls
   and enters its serial test manager; at 2× it does. So the *boot ROM hold*: a
   reset (`scheduler_reset`, the scheduler's place on the /RESET net) puts the
   governor back to 1× at the next sprint, inside the frame it comes in, and until
   the guest first reads a disk the governor's cap is the speed at which a
   millisecond's instructions still fit 16 bits (`boot_rom_speed_max_x256`:
   65,535,000 × CPI / clock). That is 1× on every Power Macintosh, 1.5× to 2× on
   the 68040 machines, 6× on a 33 MHz 68030, and no cap on anything slower. The end
   is an event and not an instruction count because the ROM's self test comes before
   the calibrations and lasts as long as the RAM is large. A new machine starts in
   the hold, a restored one past it; with no disk to read it stays on.
   While a key is held the cap is 1× on every machine (`system_keyboard_key_held`):
   a ROM looks for its startup chords a counted wait after it starts the keyboard,
   and the keyboard's reports come by the clock. The IIci's look comes a tick too
   early at 8×, and misses Command-Option-P-R.
   A machine whose ROM derives the *model* from its measured clock calls
   `scheduler_set_rom_measures_clock` (the PDM board): the floor is 1× too during
   the hold, so neither the start drop nor a back-off is measured as a slower CPU.
   HWInit measures twice, 10.5 M instructions after reset and again after the RAM
   test (215 M on a 32 MB 8100), and an 8100/80 measured at 0.25× or 1.5× is an
   unknown model. The cost is that a host which cannot keep up falls behind real
   time while the ROM runs instead of slowing the guest. The other ROMs' loops can
   land in the floor window: a loop calibrated at 0.25× and run at 1× is 4× short,
   which is what accelerated mode does to every such loop anyway.
   A pinned speed and turbo are the user's choice and are not held (turbo runs the
   authentic CPI, so its counts are right).

Below 1× the governor is what keeps a host that cannot emulate a whole frame-unit
per VBL period on the real-time clock: fewer instructions per frame-unit, the
frame-units themselves — VBL, VIA, sound, the clock — on time. The guest sees a
slower Mac, not a slow-motion one. Without it the paced accumulator (§3.8.3) pins at
its 4-frame cap and every tick runs four frames back to back: at 1.2× the real cost
the screen updates about 12 times a second and audio underruns continuously.
The cue is the accumulator rather than the utilization estimate because the
estimate alone cannot tell "can't keep up" from "busy": in a browser the next tick
(`requestAnimationFrame`) comes at the first vsync *after* the previous one
finished, so an over-budget frame loop makes ticks longer, the accumulator earns
more frame-units than the capped burst can run, and its debt overflows the cap on
every tick — a direct, binary observation of falling behind that no threshold on a
smoothed cost has to approximate (a utilization-only rule was either too eager on
a bursty boot or deaf to a sustained overload the chime could hear). A host far
over budget (the boot chime on an interpreter-only CPU) is behind on the first
ticks and lands on the fitting rung within a few hundred milliseconds (its
smoothed cost alone is over the budget by the second tick, so the first behind
tick triggers; the time bound covers a host just under that, where a capped burst
alone lasts several hundred milliseconds); a host
barely over falls behind more slowly, which costs little because the lag is still
bounded. A short hitch — one ~100 ms tick while the JIT translates a fresh page, a
disk burst — is caught up by the next couple of bursts and costs nothing, and a
constant owed remainder the host is holding (not growing) is not a cue either.
Recovery below 1× is quick (one step to the highest fitting rung after a 0.5 s
dwell, so back at 1× within a second of the host keeping up); above 1× the 2 s
dwell holds. The 0.85 climb target against the 0.90 drop ceiling forms a band the
controller cannot oscillate in: a rung it climbs to and finds over the ceiling is
left again, and the rescaled estimator then projects it over the target, so it is not
re-tried until the load eases.

The dwell/holdoff slew limit and the quantization are **correctness
requirements**, not tuning niceties: the guest calibrates
instruction-counted delays (`TimeDBRA` etc.) against the VIA at boot, so the
machine must dwell at stable speeds rather than glide. The utilization EWMA is
rescaled on every step (utilization is proportional to instructions per frame),
keeping the estimator meaningful across steps.

The measurement brackets the frame loop only, on purpose: a slow host *tick* (a
busy page, a throttled tab) is debt the accumulator catches up in a burst, not load
a slower guest CPU would relieve, so it must not drive the governor — which is why
being behind counts only while the frame loop's own cost is a real share (above
half) of the budget. A 10 Hz host with a cheap frame loop sits on the cap forever
and is never slowed.

**Audio feedback** (§5.3): `platform_audio_ring_fill()` reports the host ring's
fill fraction against its target depth, or `< 0` where the signal doesn't exist —
headless, or audio idle. On wasm the worklet publishes periodic fill reports in the
ring header, which the emulator thread reads atomically — no round trips. The
governor treats the signal as strictly optional — and as the safety net behind
the accumulator cue, not the primary one: the ring also reads below half while it
fills at a sound's start and drains at its end (the signal stays live for half a
second after the last push), so a draining ring blocks climbing at once but backs
the guest off only after 0.75 s.

**Headless**: the governor's input is the paced main loop's host-timing signal,
which the budget-driven headless path never produces — so headless always runs the
authentic CPI (paced) or the pinned `machine.scheduler.speed` (accelerated), which is also
the calibration-safe configuration (a constant speed is self-consistent with the
guest's boot-time calibration).

---

### 3.2 Cycle and instruction bookkeeping — in detail

This is the most misunderstood part of the scheduler. Read it carefully.

#### 3.2.1 The four counters

| Field                 | Meaning                                                              | Updated when                               |
|-----------------------|----------------------------------------------------------------------|--------------------------------------------|
| `cpu_cycles`          | Authoritative "now," in cycles, **as of the last sprint boundary**.  | End of each sprint iteration.              |
| `total_instructions`  | Retired instruction count **as of the last sprint boundary.**        | End of each sprint iteration.              |
| `sprint_total`        | Instructions the current sprint was *planned* to execute.            | Set at sprint setup; zeroed at sprint end. |
| `sprint_burndown`     | Instructions still remaining in the current sprint.                  | Decremented by the CPU decoder per instr. |

Between sprints, `sprint_total == sprint_burndown == 0`. During a sprint,
`0 ≤ sprint_burndown ≤ sprint_total`.

#### 3.2.2 Deriving "live" now from the counters

`s->cpu_cycles` is deliberately stale during a sprint. When code elsewhere in the
emulator asks for the current cycle or instruction count, the scheduler computes the
answer on the fly:

```c
// scheduler.c
static uint64_t current_cpu_cycles(struct scheduler *s) {
    uint64_t in_sprint = s->sprint_total - s->sprint_burndown; // slots consumed so far in this sprint
    if (in a sprint) // slots an early end gave back are not time
        in_sprint -= g_sprint_io.unrun_slots;
    return s->cpu_cycles + in_sprint * avg_cycles_per_instr(s);
}
```

```c
// scheduler.c
uint64_t cpu_instr_count(void) {
    uint32_t in_sprint = s->sprint_total - s->sprint_burndown;
    if (in a sprint) // slots that were not instructions
        in_sprint -= g_sprint_io.phantom_instructions + g_sprint_io.unrun_slots;
    return s->total_instructions + in_sprint;
}
```

Both formulas start from the same quantity — slots consumed in the current sprint —
and both leave out the slots an early sprint end left unrun (`memory_end_sprint`:
an exception, a STOP, a trace step), exactly as the end-of-sprint accounting does.
They then scale it two different ways: by CPI for cycles, I/O-stall phantom slots
included (bus time); for instructions, less those phantom slots too.  So neither a
count nor a clock read mid-sprint — an exception-ring entry, a log record, an event
armed from "now" by the exception path — runs ahead of a later read (#480).  The
E-sync penalty's own reconstruction of "now" (`memory_io_esync_penalty`) leaves the
unrun slots out the same way.

**Why this scheme?** It lets the CPU decoder hot-loop decrement a single `uint32_t`
(`sprint_burndown`) per instruction without having to touch `cpu_cycles`,
`total_instructions`, or the event queue. Reconciliation happens only when it actually
matters (sprint end, mid-sprint event scheduling, IRQ line change).

#### 3.2.3 Reconciling the sprint counters

When something mid-sprint needs a stable view of the counters (scheduling a new event,
reacting to an IRQ line change), the scheduler **reconciles** without actually ending
the sprint:

```c
// scheduler.c
static void reconcile_sprint(struct scheduler *s) {
    uint32_t executed = s->sprint_total - s->sprint_burndown;
    s->sprint_total = executed;      // shrink the plan to what's already done
    s->sprint_burndown = 0;          // no more pending work in this "plan"
}
```

After reconciliation:

- `cpu_instr_count()` still returns the same value (it depends on `sprint_total -
  sprint_burndown`, which is unchanged).
- `current_cpu_cycles(s)` still returns the same value (same reason).
- Any new event scheduled gets a timestamp computed from a now-stable baseline.
- The CPU decoder is still running; it will see `sprint_burndown == 0` and exit its
  inner loop at the next instruction boundary.

Critically, **`reconcile_sprint()` does not update `s->cpu_cycles` or
`s->total_instructions`**. Those get updated only in the sprint-finalization code in
`scheduler_run_instructions`. This is what makes it safe to call from deep inside a
memory write.

The flip side is that the effective CPI and the carried sub-cycle remainder must not
change inside a sprint: `current_cpu_cycles` multiplies the slots already run by
`cpi_eff_x256`, so a new value would re-date cycles that have already happened, and a
reconcile does not help (the executed slots stay in the product). Every path that
changes them — machine build, restore, the pacing setters, the governor — runs between
frames, and `scheduler_update_cpi_eff` asserts that no sprint is in flight.

#### 3.2.4 Worked example

Assume a machine with CPI=4 (any pacing mode — CPI doesn't depend on it). The
scheduler finished its last sprint at cycle 1,000 having retired 250 instructions.
State:

```
cpu_cycles=1000  total_instructions=250  sprint_total=0  sprint_burndown=0
```

Next event is at cycle 1,040. We plan a sprint of `(1040 - 1000) / 4 = 10` instructions:

```
cpu_cycles=1000  total_instructions=250  sprint_total=10  sprint_burndown=10
```

The decoder runs 3 instructions:

```
cpu_cycles=1000  total_instructions=250  sprint_total=10  sprint_burndown=7
                                              ^^ still stale
current_cpu_cycles(s) = 1000 + (10 - 7) * 4 = 1012
cpu_instr_count()     = 250  + (10 - 7)     = 253
```

A VIA write at this point schedules a new event "in 100 cycles." Scheduler calls
`reconcile_sprint()`:

```
cpu_cycles=1000  total_instructions=250  sprint_total=3  sprint_burndown=0
current_cpu_cycles(s) = 1000 + 3 * 4 = 1012   (unchanged)
cpu_instr_count()     = 250 + 3      = 253    (unchanged)
```

The new event is inserted at timestamp `1012 + 100 = 1112`. The decoder's next check of
`sprint_burndown` sees 0 and exits the inner loop. The sprint finalizer then runs:

```
executed = sprint_total = 3
total_instructions += 3          -> 253
cpu_cycles += 3 * 4              -> 1012
sprint_total = 0
```

Finally `process_event_queue` fires any events with `timestamp <= 1012` — the
1,040-cycle event is still 28 cycles away, so no event fires yet, and a new sprint is
planned.

---

### 3.3 Scheduling an event

```c
sched_event_t ev = scheduler_new_event_type(scheduler, source, "name", callback); // in construct
event_t *scheduler_new_cpu_event(scheduler, ev, data, cycles, ns);
```

An event type is registered once, by its owner, as (source, event name,
callback); registration returns a handle (`sched_event_t`) that the owner keeps
in its state.  Posting, cancelling and asking whether an event is pending all
take the handle, so none of them searches the type table.  Exactly one of `cycles` or `ns` must be non-zero
([scheduler.c](../../../../src/core/scheduler/scheduler.c)); a delay in `ns` is converted to
cycles at the machine frequency (§3.1), a sub-cycle delay rounding up to one cycle. The pipeline
([scheduler.c](../../../../src/core/scheduler/scheduler.c), `scheduler_new_cpu_event_ex`):

1. **Invariant check** (`CHECK_INVARIANTS(s)`) and queue integrity check
   (`validate_cpu_events`).
2. **`reconcile_sprint(s)`** — stabilize the counters so `current_cpu_cycles(s)` is
   accurate for the next step.
3. **`add_event_internal`**:
   - `now = current_cpu_cycles(s)`
   - `event->timestamp = now + cycles`
   - `insert_event_queue` — walk the list, insert at the first position where the next
     node has a strictly greater timestamp. New events tie-break *after* existing events
     with the same timestamp (see the loop in `insert_event_queue`).
4. **Invariant check** again.

Because `now` is computed *after* `reconcile_sprint`, the new event is always placed
relative to an accurate baseline — not to the stale `s->cpu_cycles`.

#### 3.3.1 Event removal

- `remove_event(s, ev)` — remove every pending event of type `ev`.
- `remove_event_by_data(s, ev, data)` — as above but also match `data`.
- `has_event(s, ev)` — whether an event of type `ev` is pending.  It is asked of a
  handle, so two instances of one device class never see each other's events.

Both remove variants share one body and walk the full list; removing an event is `O(n)`,
and so is `has_event` — deliberately, since the queue is a handful of entries deep.

#### 3.3.2 Periodic events

`scheduler_new_cpu_event` takes an optional sixth argument, `periodic`: the event
then re-arms itself inside the scheduler at `timestamp + interval` (the interval it
was armed with, in cycles) until something cancels it. Two details are load-bearing
([scheduler.c, `process_event_queue`](../../../../src/core/scheduler/scheduler.c)):

- The next occurrence is computed from the *scheduled* time, not the dispatch time,
  so a periodic never drifts the way a handler re-arming itself from "now" does.
- It is inserted *before* the callback runs, so a handler that cancels its own event
  (`remove_event`, `scheduler_forget_source`) finds the next occurrence and removes
  it; re-arming afterwards would silently reinstate what the handler just cancelled.

A checkpoint carries the interval and the flag, so a restored periodic keeps firing.

#### 3.3.3 Re-arming from the deadline

An event fires when the sprint that reaches it ends, up to one instruction late,
and `scheduler_new_cpu_event` dates a new event from that overshot "now".  A
handler that re-arms itself with it adds the overshoot (0 to CPI-1 cycles) to
every period, so its rate depends on the effective CPI.  A device whose period is
not a constant interval re-arms from the cycle its event was due at instead:
`scheduler_event_deadline(s)`, valid inside an event callback, and
`scheduler_new_cpu_event_at(s, ev, data, cycle)`, a one-shot at an absolute
cycle (one already past fires at the next dispatch).  It keeps any sub-cycle
remainder of the period itself, converting its rate with `scheduler_frequency`.
The 6522's free-running T1 (`via.c`: every period exactly N + 2 phi2 cycles from
the time-out) and the ASC's sample pump (`asc.c`: frequency/rate cycles, the
remainder carried in the chip) do; every other device re-arms from "now".

---

### 3.4 Running the CPU: the sprint loop

The main execution path is
`scheduler_run_instructions` ([scheduler.c](../../../../src/core/scheduler/scheduler.c)). At a high level:

```c
while (remaining_cycles > 0) {
    // 1. Decide how far to run this sprint
    cycles_to_execute = remaining_cycles;
    if (cpu_events != NULL) {
        cycles_to_event = cpu_events->timestamp - cpu_cycles;   // never negative (invariant)
        cycles_to_execute = min_u64(cycles_to_event, remaining_cycles);
    }
    instr_to_exec = cycles_to_instructions(s, cycles_to_execute); // >= 1 when any cycles remain
    if (debugger_active && !cpu->run_sprint_probed)
        instr_to_exec = 1;                                       // single-step in debugger (§3.4.5)

    // 2. Execute the sprint
    sprint_total = sprint_burndown = instr_to_exec;
    g_sprint_io.burndown = &sprint_burndown;                    // expose to I/O penalty mechanism
    g_sprint_io.cpi_x256 = cpi_eff_x256;                                // effective CPI (== cpi<<8 unless accelerated)
    g_sprint_io.phantom_instructions = 0;
    cpu_run_sprint(cpu, &sprint_burndown);                       // CPU runs until burndown hits 0
    g_sprint_io.burndown = NULL;

    // 3. Finalize: fold the sprint's work into the authoritative counters
    executed_slots = sprint_total;                               // may have been shrunk by reconcile
    phantom = g_sprint_io.phantom_instructions;
    sprint_total = 0;
    advance_x256 = executed_slots * cpi_eff_x256 + cycle_frac_x256;
    executed_cycles = advance_x256 >> 8;                         // whole cycles advance…
    cycle_frac_x256 = advance_x256 & 0xFF;                       // …the fraction carries (0 at integer CPI)

    total_instructions += (executed_slots - phantom);            // only real instructions count
    cpu_cycles += executed_cycles;                               // but all cycles count
    remaining_cycles -= executed_cycles;                         // (saturating at fractional CPIs)

    // 4. Fire events due at or before the new cpu_cycles
    process_event_queue(&cpu_events, cpu_cycles);

    // 5. Debugger probe (breakpoints, logpoints, watchpoints) -- after step 4,
    //    so a breakpoint stop never leaves an overdue event queued (#419).
    //    Skipped when the sprint ran nothing (owed stall slots took it, §3.4.2)
    //    and the PC did not move: the instruction there was probed already (#476).
    //    Without probes (memory logpoints and watchpoints need none), a
    //    watchpoint that fired and ended the sprint stops here.  A probed
    //    sprint (§3.4.5) says whether this probe is still due.
    if (debugger_active ? (cpu_ran || pc_moved) && debug_break_and_trace()
                        : debug_take_watch_hit(debugger)) break;
}
```

#### 3.4.1 How sprint length is chosen so events fire on time

Look at step 1 carefully: `cycles_to_execute` is **clamped** to the gap between the
current `cpu_cycles` and the timestamp of the head event. The sprint will not execute
past the next event — unless instruction atomicity forces it (§3.6).

This is the mechanism that guarantees precise event timing. Sprints are **shaped around
events**, not the other way around. A long "max-speed" burst of instructions still gets
chopped into short sprints if events are dense on the queue.

#### 3.4.2 I/O penalties shorten sprints mid-flight

Some memory accesses (slow I/O, bus stalls on SE/30 PDS) cost more than CPI cycles.
Rather than lie about this, the emulator converts the surplus cycles into **phantom
instructions** that are deducted from `sprint_burndown`:

```c
// scheduler.h — memory_io_penalty
g_sprint_io.penalty_remainder += extra_cycles << 8;  // whole cycles onto the x256 grid
burn = g_sprint_io.penalty_remainder / g_sprint_io.cpi_x256;
if (burn > 0) {
    g_sprint_io.penalty_remainder -= burn * g_sprint_io.cpi_x256;
    g_sprint_io.phantom_instructions += burn;
    *g_sprint_io.burndown -= burn;           // ends the sprint sooner
}
```

Effect: an I/O-heavy sprint finishes after fewer real instructions than planned, but
the cycle count still advances correctly because `cpu_cycles` is increased by
`sprint_total * CPI` — including the phantom instruction slots. The `phantom` count
is subtracted from `total_instructions` in step 3 above so the *instruction* counter
only reflects real work.

A stall longer than what is left of the sprint does not stop at the sprint's end: the
event there fires on time while the CPU is still waiting on its bus cycle. The slots
past the end are owed (`io_stall_slots`, via the sprint-time alias `g_sprint_io.stall_owed`)
and burned first in the next sprint, before the CPU runs anything. Clamping instead —
dropping the overflow — made the total stall depend on where events happened to fall.
In a debugged core without `run_sprint_probed` (§3.4.5) every sprint is one slot, so a stall of several slots becomes several
sprints that run no instruction. The debugger probe skips those: it used to probe the
instruction at the PC again after each one, running its breakpoint condition and PC
logpoints once per stall slot instead of once per execution (#476).

The sub-CPI remainder belongs to the scheduler (`io_penalty_remainder`, in its
checkpointed prefix and zero on a new machine), so sub-CPI penalties accumulate
correctly over time and a restore resumes them exactly. `g_sprint_io.penalty_remainder` is
its sprint-time alias: copied in at sprint start, copied back at sprint end. Outside a
sprint (an inspection access dispatching into a device handler) `memory_io_penalty`
returns early and never touches timing.

#### 3.4.3 IRQs cut the current sprint short

IRQ lines are raised by devices at arbitrary points (VIA timer expiry, SCC RX ready,
etc.), usually from inside an event callback. The code path is:

```
device raises IRQ -> machine_irq_update() -> cpu_set_ipl(cpu, level), cpu_reschedule()
```

`cpu_reschedule(scheduler)` is just `reconcile_sprint()` on the machine's scheduler
([scheduler.c](../../../../src/core/scheduler/scheduler.c)) — idempotent, and a no-op
outside a sprint. It sets
`sprint_burndown = 0` while leaving all derived quantities (`current_cpu_cycles`,
`cpu_instr_count`) intact. That has two effects:

1. **The sprint ends at the next instruction boundary.** The CPU decoder's inner loop
   `while (*instructions > 0)` in [cpu_68000.c](../../../../src/core/cpu/cpu_68000.c)
   sees 0 and returns.
2. **Any events that the IRQ handler itself scheduled get accurate "now" timestamps**,
   because the reconcile happened before `add_event_internal` reads
   `current_cpu_cycles(s)`.

After the sprint returns, the sprint loop finalizes counters, drains due events via
`process_event_queue`, and iterates. The next call to `cpu_run_sprint` runs
`cpu_check_interrupt` in its prologue (`m68k_sprint_enter`, [cpu_sprint.h](../../../../src/core/cpu/cpu_sprint.h))
and enters the exception handler.

End-to-end latency from `cpu_reschedule()` to exception-vector entry is therefore at
most **one instruction** (the one in flight when burndown was zeroed) plus the
sprint-loop-iteration overhead. This matches real 68000 behavior, which also samples
IPL at instruction boundaries.

The same mechanism is what `scheduler_stop()` uses
([scheduler.c](../../../../src/core/scheduler/scheduler.c)): it sets `running = false`
and calls `reconcile_sprint` to cut the sprint short at the next boundary so the outer
`while (remaining_cycles > 0)` loop can exit promptly.

#### 3.4.4 Ending a sprint early: `memory_end_sprint()`

Some instructions end the sprint at their own boundary rather than at the planned end:
an exception the memory system raises (a page fault, a bus error — `memory_signal_bus_error`
and the PMMU fault paths), a `STOP`, an SR write that sets the trace bit, and the trace
clamp to one instruction. All of them go through

```c
static inline void memory_end_sprint(uint32_t *instructions) {
    g_sprint_io.unrun_slots += *instructions;   // planned, not run
    *instructions = 0;                       // the decoder loop exits
}
```

and the finalizer takes those slots off the sprint: `executed_slots = sprint_total -
unrun`. Neither the clock nor `total_instructions` advances for them. A CPU that is
still stopped then sleeps to the next event on the idle path (§3.4), which advances time
without counting instructions — or, with nothing queued at all, sleeps out the run's
budget, so the frame completes and the next one pulses the VBL that wakes it (ending
the run instead left the frame open and the machine standing still while reporting
running); one that took an exception simply runs on in the next sprint.

**Never end a sprint with a bare `*instructions = 0`.** That leaves the slots in the
plan, so the finalizer books all of them: the clock jumps to the next event and the
instruction count rises by the same amount while the CPU executes nothing. The stall
lasts exactly as long as the gap to whichever event comes next, which makes guest
behaviour depend on unrelated event density. On a IIci under A/UX — whose kernel touches
user memory with `MOVES` and page-faults constantly — a fault froze the CPU until the next
event (127,000 cycles, ~5 ms, in the case traced), and an 11 ms ADB poll that did nothing
the guest could see was what kept those freezes short.

---

#### 3.4.5 Probing for the debugger

While a breakpoint or a PC logpoint is enabled (`debug_active`), the
scheduler runs the CPU through `run_sprint_probed` of its `sched_cpu_if_t`:
sprints of the usual length, with the debugger's probe
(`debug_break_and_trace`) inside them, before each instruction an instrument
may fire at.  Which those are, `debug_probe_site` (`debug.c`) says: the
instructions an enabled instrument covers by logical address, those in the
physical memory one covers, and the return addresses of call spans.  The
cores ask when they decode an instruction and keep the answer in the decoded
page, so every other instruction runs exactly as without instruments
([predecode.md](../cpu/predecode.md) §3.17).

Sprints are not cut to one instruction because where a sprint ends decides
what the guest does: on the PowerPC the last slot never folds a branch
([ppc.md](../cpu/ppc.md) §3.5), and on the 68K the interrupt timing shifted.
An instrument, hit or not, leaves the guest where it would have been
without it (`tests/integration/debug-inert`).

The return value (`sched_probe_t`) says whether the instruction at the PC has
been probed; the probe after a sprint's last instruction stays the
scheduler's, after the due events have fired, and asks no site.  A breakpoint
gives the rest of the sprint back with `memory_end_sprint`.  A core without
`run_sprint_probed` (none of the main CPUs) gets one-instruction sprints with
the probe in between.

When an instrument is added, removed, enabled or disabled, the next sprint
starts by having the cores decode again (`debug_sites_sync`), once for any
number of changes; a change made inside a sprint, by a condition or a
template, takes effect at its next instruction.

A probe inside a sprint charges the guest no bus time for a device its
condition or template reads. Memory logpoints and watchpoints need no probe on
any core: with only those armed, sprints run as always (`memory.md` §3.4).

### 3.5 Event firing and callback semantics

After sprint finalization, `process_event_queue(&queue, cpu_cycles)` drains every event
with `timestamp <= cpu_cycles`:

```c
// scheduler.c
while (*queue != NULL && (*queue)->timestamp <= current_time) {
    event_t *e = *queue;
    *queue = e->next;
    e->type->callback(e->type->source, e->data);  // callback may schedule more events
    free(e);
}
```

A few important properties:

- **Multiple events may fire in a single call** if their timestamps are all `<=
  cpu_cycles`. This happens naturally when two events are scheduled at the same tick,
  or when the sprint overshot both (§3.6).
- **Callbacks may schedule new events.** Those new events are inserted into the queue
  via `scheduler_new_cpu_event`, which goes through the full reconcile → insert path.
  Because the new event gets `timestamp = current_cpu_cycles(s) + cycles`, it is always
  in the future relative to the current sprint baseline.
- **Callbacks run with `sprint_total = 0`** (the sprint has been fully reconciled at
  this point). So `cpu_instr_count()` and `scheduler_cpu_cycles(s)` report the exact
  end-of-sprint value.

---

### 3.6 Instruction atomicity and the overshoot bound

The CPU decoder cannot stop mid-instruction: once it has started decoding, it runs the
instruction to completion. This is the *only* source of timing imprecision in the
scheduler.

#### 3.6.1 The overshoot scenario

Consider an event scheduled at timestamp `T` while `cpu_cycles = T - N`:

- If `N >= CPI`: `cycles_to_instructions(N)` returns `floor(N / CPI)`, and the sprint
  consumes at most `N` cycles, stopping at or before `T`.
- If `0 < N < CPI`: we still need to execute at least one instruction to make progress,
  so `cycles_to_instructions` rounds up to 1.
  The sprint consumes `CPI` cycles, overshooting the event by `CPI - N` cycles.

Worked example with `CPI = 12` (the scheduler default):
- Event at `T + 11`, `cpu_cycles = T`.
- `cycles_to_instructions(11)` = 1 (the "at least 1" clause).
- Sprint runs 1 instruction = 12 cycles. `cpu_cycles` becomes `T + 12`.
- Event at `T + 11` is now 1 cycle "in the past" — fires on this iteration's
  `process_event_queue` call.

**Maximum overshoot is one instruction, `CPI - 1` cycles**, which at 12 CPI is ~1.5 µs
of emulated time. The CPI that counts is the *effective* one when the governor has
raised it above the authentic (§3.1.3): `max_overshoot_cycles` is the larger of the two.

#### 3.6.2 Relaxed invariant

The strict invariant "every queued event has `timestamp >= cpu_cycles`" is therefore
relaxed to:

```
every queued event satisfies: timestamp + max(CPI, ceil(cpi_eff)) >= cpu_cycles
```

Both `validate_cpu_events` and `scheduler_check_invariants` enforce the relaxed form on
the queue head — the sort order bounds every later entry by it
([scheduler.c](../../../../src/core/scheduler/scheduler.c)). This allows the brief
window during a sprint iteration where the head event is slightly in the past but has
not yet been processed. Once `process_event_queue` has run, the strict form holds again:
it fires everything due at or before `cpu_cycles`, including anything a callback or a
periodic re-arm queued there, so the sprint loop asserts `timestamp >= cpu_cycles` after
it. The sprint itself is checked against its plan: it never runs more slots than
`instr_to_exec`.

#### 3.6.3 Mitigations when overshoot matters

If a device needs tighter-than-CPI timing (e.g., an SCC shift register), the common
patterns are:

- Schedule the event farther in advance so `N >> CPI`.
- Re-read the current time inside the callback via `scheduler_cpu_cycles(s)` and
  compensate (most VIA/SCC device models already do this for edge timings).

---

### 3.7 Mode switching and the CPI invariant

Between `paced` and `unthrottled`, `scheduler_apply_pacing` touches **only pacing state**
(it resets the wall-clock estimators, §3.8.3); CPI never changes with the mode. As long
as the machine never enters `accelerated`, the governor never slows it (`min_speed =
1`, or a host that keeps up) and the `machine.scheduler.cpi` debug override is untouched, the
linear relationship

```
cpu_instr_count() * CPI == cpu_cycles
```

holds globally, and switching modes mid-run creates no discontinuity of any kind in
the guest timeline — `cpu_cycles` stays monotonic and future instructions keep
advancing it at the same rate.

Any change of mode, speed, floor or cap re-derives the effective CPI and clears the
fractional remainder symmetrically, so no governed or accelerated speed leaks across
the change; but time spent at a speed other than 1× advances `cpu_cycles` at a
different number of cycles per instruction, making the relationship above piecewise
from then on (like a `machine.scheduler.cpi` override would).

The authoritative quantity is still `cpu_cycles`. If you need elapsed emulated time,
use cycles (or `scheduler_time_ns`); instruction counts are a derived, display-level
view.

**Checkpoint restore:** `total_instructions` is in the scheduler's saved block
(§5), so a restore carries the machine's own count rather than estimating it from
`cpu_cycles / cpi`, which time spent accelerated would skew.

---

### 3.8 VBL injection and per-target pacing

Both targets run the **same execution model**, built from one atomic step — the *VBL
frame-unit*. They differ only in **pacing**: how fast the run loop issues frame-units.

| Target   | Goal                                              | Pacing                                | Run loop                          |
|----------|---------------------------------------------------|---------------------------------------|-----------------------------------|
| Headless | Reproducibility — same budget ⇒ identical output  | As fast as the host allows (unthrottled) | pump / REPL loop, one frame-unit per iteration |
| WASM     | Real-time playback synced to the browser's render | Host-clock-driven                     | `scheduler_main_loop` per `requestAnimationFrame` |

#### 3.8.1 The VBL frame-unit

`scheduler_run_frame(s, pacing)`
([scheduler.c](../../../../src/core/scheduler/scheduler.c)) is the atomic step, run under
the host's pacing it is handed (`scheduler_apply_pacing`):

1. `pulse_fire(&s->frame)` — the frame tick the board connected (`scheduler_frame`) in
   its family's connect: the machine's VBL (VIA CA1, the cards' VBLs, …). It opens a
   frame-unit only when none is in progress (`frame_cycles_left == 0`).
2. `scheduler_run_instructions` for one VBL period's worth of instructions — exactly one VBL
   period of emulated time.

So the VBL is **not** a scheduler event; it is injected imperatively, once at the start
of every frame-unit. A run is just a sequence of frame-units:

```
[VBL, run 1/60.15 s] [VBL, run 1/60.15 s] [VBL, run 1/60.15 s] …
```

This is the sense in which **VBLs define frames** (see "Common misconceptions"): the
loop drives VBLs, and the emulated time between two VBLs is one frame. Every target
sees this identical sequence; only the wall-clock spacing between iterations differs.

#### 3.8.2 Headless: unthrottled, one frame-unit at a time

Headless does not arm any VBL event. Its run loops
([headless_main.c](../../../../src/platform/headless/headless_main.c)) call
`scheduler_run_frame()` back-to-back as fast as the host CPU allows:

- one loop (`hl_pump_once`: a frame-unit while the machine runs, then the mailbox
  drain) serves the script file, stdin, the REPL and the daemon alike — each statement
  is a job the drain steps on the emulator thread, and the loop pumps while it waits for the job's result,
  emitting the ~1 Hz heartbeat and polling the daemon socket for disconnect / `stop`;
- so the REPL stays responsive to Ctrl-C and the `--max-cycles` cap, and a
  `machine.scheduler.run` with no budget holds the statement until the machine stops.

An instruction-budget `machine.scheduler.run N` schedules a `run_stop_event`; the inner
`scheduler_run_instructions` inside a frame-unit clamps to it (§3.4.1), so the budget stops mid-frame.
The budget is a stretch of guest time, `N` instruction slots long: I/O stalls use slots up
(§3.4.2), and at a fractional effective CPI (§3.1.2) its end rounds to a whole cycle, so
`instr_count` can move by a little less or more than `N`. The job that issued it is held until
that mode ends (§3.8.5).

`machine.debug.step N` (`scheduler_step`) counts instructions instead: it arms no event, and
runs one instruction per sprint (after the stall slots the sprint carries), `N` times. It
therefore runs exactly `N` at every speed and across every stall, and `step N` ends where `N`
single steps do. PowerPC branches count too: a run folds them into no time, but a sprint's last
slot never folds, so stepping charges each a slot and guest time runs slightly longer than in a
run. An instruction that faults counts as one, though `instr_count` leaves it out. A CPU asleep
in `STOP` or doze is slept through; a step gives up, with the reason `asleep`, when nothing has
woken it for two VBL periods (`STEP_SLEEP_VBLS`), as on a machine that is powered off. `machine.scheduler.run` with no argument runs until a breakpoint, `machine.scheduler.stop`,
a client's stop or its disconnect; a headless script waits for that (its next
statement sees the stopped machine), the browser's terminal does not.

No `host_time_ms()` value ever feeds guest execution on the headless path.

#### 3.8.3 WASM: host-clock-driven pacing

`scheduler_main_loop(config, now_msecs, pacing)` is called once per `requestAnimationFrame`
([em_main.c](../../../../src/platform/wasm/em_main.c)). It maps the elapsed host time onto a
whole number of frame-units and runs that many via `scheduler_run_frame()`:

- **`schedule_paced`** (default; "Real-Time" in the web2 toolbar): a wall-clock
  accumulator. Elapsed host time accumulates in `vbl_acc_error`; each whole
  `MAC_VBL_PERIOD` earns one frame-unit, capped at `PACED_MAX_CATCHUP` (4) per tick.
  At a ~60 Hz host this is 1 frame-unit per tick in steady state (one repeat/skip
  every ~7 s of oscillator drift — imperceptible); on 59.94/75/120/144 Hz and VRR
  displays the long-term rate converges to 60.147 Hz exactly. The cap prevents the
  catch-up death-spiral on a slow host: without it, `floor(vbl_acc_error / P)` is
  unbounded and each oversized burst lengthens the next tick's period — positive
  feedback that could pile ~60 frame-units into one tick. Under a host whose
  *ticks* are slow the accumulator saturates and the emulator simply lags real time
  by a bounded amount; under a host whose *frames* are slow (one frame-unit costs
  more than a VBL period) the governor slows the guest CPU until they fit again
  (§3.1.3), so the accumulator stays near zero instead of sitting on the cap.
- **`schedule_accelerated`** ("Accelerated"): shares the paced wall-clock
  accumulator verbatim — same `vbl_acc_error` math, same `PACED_MAX_CATCHUP` cap —
  so its timebase (VBL cadence, and everything cycle-derived) is real-time exactly
  like paced. It differs from paced only in the effective CPI *inside* each
  frame-unit (§3.1.2): more instructions per frame, correct clock. This is the
  "faster machine, correct time" mode a CPU-bound title (e.g. Marathon's software
  renderer) wants. By default the adaptive governor (§3.1.3) picks the speed from
  the measured per-frame host cost, evaluated right here in the main loop's
  timing-update tail.
- **`schedule_unthrottled`** ("Fast-Forward"): as many frame-units as fit in the
  turbo slice set by `scheduler_set_turbo_slice` (web2: 16 ms; its loop re-enters
  at once in turbo, with the canvas drawn on a render thread of its own), or,
  with no slice set, in `TURBO_HOST_HEADROOM` (70%) of the smoothed host loop
  period, leaving the rest for a run loop that shares its frame. Emulated time outruns real time on a fast host. The first tick after
  init / checkpoint restore / mode switch has no `host_secs_per_vbl` estimate yet
  (it's `NAN`) and is explicitly guarded to run exactly 1 frame-unit — a float→int
  conversion of NaN is undefined behaviour. The tail of each tick also measures
  what the mode achieved — the frame-units run times the VBL period, over the
  host time since the previous tick — into `turbo_ratio` (EWMA, `TURBO_RATIO_ALPHA`),
  which is the mode's speed figure (§3.8.6).

A smoothed EWMA of host seconds per VBL/loop drives the turbo heuristic; a >1 s gap
(tab backgrounded) resets rather than fast-forwarding. `scheduler_apply_pacing` resets
the estimators and the accumulator on every switch, so turbo-shaped estimates never
leak into paced pacing.

#### 3.8.4 Determinism

Because the frame-unit sequence is fixed — a constant number of instructions per
frame-unit, with the VBL always at the frame boundary — guest state at a given
instruction budget is a pure function of the budget, on **both** targets. Pacing only
changes *how many* frame-units a single host tick batches and *when* you observe the
result; it never changes the guest sequence or the stop point.

Headless makes this directly usable: a fixed `machine.scheduler.run N` lands on the same guest
state every run, regardless of host load or where read-only commands (`screenshot`,
`screen.checksum`) sit in the script. The web2 e2e login test relies on the same
property — a fixed budget reproduces, bit-for-bit, the framebuffer the headless
integration test captures. With CPI fixed per machine (§3.1.1) this holds in `paced`
and `unthrottled` alike: paced web2, turbo web2, and headless reproduce each other
exactly at any given budget.

**`accelerated` is non-deterministic by construction** and excluded from this
guarantee: its guest timeline depends on the speed setting and, under the adaptive
governor, on host load. So is a browser `paced` run on a host that falls behind,
since the governor then slows the guest (§3.1.3). Never pin an instruction budget or a
checkpoint-replay expectation against accelerated mode — determinism-sensitive
consumers (fixed-budget tests, reproduction) use `paced` with the authentic CPI, and
in the browser set `machine.scheduler.min_speed = 1` so host load cannot move it. Headless
is never governed.

#### 3.8.5 Modes: every run has an owner and a reason

A run started by `scheduler_run_with_budget` (`machine.scheduler.run [N]`) or `scheduler_step`
(`machine.debug.step N`) is a **mode**: the scheduler records whose it is — `platform_current_client()`, the client
whose request the emulator thread was serving, 0 for the tick or a signal — and,
once it stops, why (`sched_stop_reason_t`: `budget`, `breakpoint`, `stop_request`,
`cancelled`, `assert`, `asleep`). `scheduler_stop()` is `scheduler_stop_reason(s,
SCHED_STOP_REQUEST)`; `run_stop_event` and the breakpoint path set their own reason;
`scheduler_stop_owned(s, owner)` stops only a mode with that owner (0 = any), which is
what lets one client's stop leave another's run alone.

Both edges go out as events (`src/core/event/event.h`, delivered on the mailbox's
event ring in the browser):

```
mode_started {mode, owner, budget}
mode_ended   {mode, owner, reason, pc, instr_count}
```

`mode_ended` is emitted exactly once per mode, at the point where `running` drops: at
the end of `scheduler_run_frame` for a stop from inside the frame (budget, breakpoint),
or from `scheduler_stop_reason` itself for one from outside (a `machine.scheduler.stop` leaf
served between ticks). A machine that is already stopped reports nothing. The mode
fields live outside the checkpointed block: a restored machine starts with no mode open.

The same end of `scheduler_run_frame` calls the process's frame hook
(`scheduler_set_frame_hook`) when `frame_cycles_left` has just reached zero, i.e.
when the call completed a frame-unit; a frame cut short calls nothing until the
call that finishes it.  The screen recorder counts frame-units with it
([record.md](../record/record.md) §1); the scheduler does not depend on its user,
and with no hook set the cost is one NULL test.

#### 3.8.6 The two speed figures

The status bar shows two numbers about speed, and each is one quantity with one
definition, derived from a signal the scheduler already has. They answer two
different questions and must not be read as one.

**Speed (×): how fast the emulated machine runs against the original.**
`scheduler_effective_speed_x256` (scheduler.c), announced on change as the `speed`
event and read back as `machine.scheduler.speed`. It is the CPU multiplier times the rate
the guest's clock runs at against real time:

| Mode | Clock vs real time | CPU multiplier | Speed figure |
|---|---|---|---|
| paced | 1 by construction (the accumulator, §3.8.3) | the governor's pick, 1× unless the host fell behind (§3.1.3) | the multiplier: `1×`, or `0.5×` on an overloaded host |
| accelerated | 1 by construction | the pin or the governor's rung, up to `max_speed` | the multiplier: `1.5×` … `8×` |
| unthrottled | as fast as the host allows | 1 (authentic CPI) | the measured ratio `turbo_ratio`, quantized to a tenth below 10× and a whole number above; `1×` until the first tick has measured it |

Two things make this one definition rather than two. First, in paced and accelerated
the ratio of emulated to real time is 1 *by design*: a deviation is lag the
accumulator repays within a few ticks, not speed, so the multiplier is the whole
figure and the chip steps exactly along the governor's ladder (§3.1.3) instead of
jittering around 1.00. Second, in unthrottled the multiplier is exactly 1 and the
whole figure is the clock, so the measured ratio is the whole figure. Sleep does not
enter: a dozing guest at 1× is a machine running at the original's speed that happens
to be idle, as the original would be.

The multiplier is the governor's state, so it changes a few times a second at most and
is pushed on change. The turbo ratio is a measurement; the EWMA and the quantization
keep its announcements to the same cadence. The headless pump never calls
`scheduler_main_loop`, so its unthrottled speed reads `1×` — there is no display to
read it on, and `machine.scheduler.run N` is budget-driven, not time-driven.

**MIPS: how fast this host emulates, in instructions per host second, while the
guest CPU is awake.** Measured in the browser's run loop (`em_main.c`, the perf
sample every `PERF_UPDATE_INTERVAL` ticks): the instructions retired in the window,
over the host time the run loop spent inside `scheduler_main_loop` *less* the host
time `scheduler_run_instructions` spent fast-forwarding a stopped CPU to its next
event (`scheduler_sleep_host_ms`: two clock reads per sleep, none per event slept
through). Three consequences, all intended:

- **Sleep does not dilute it.** A Mac OS X desktop that dozes 99 % of the time shows
  the rate the host achieves during the 1 % it runs, not 1 MIPS. This is what the
  speed figure needs for a reference: the original's CPU would sleep too.
- **It is the host's rate, not the guest's.** Under paced a fast host runs each
  frame's instructions in part of the frame and waits out the rest, so the figure is
  *above* what the guest retires per real second (a 60 MHz, CPI 1 Power Macintosh 6100
  retires 60 M per second at `1×` and the host may show 160). Read together: the host
  could run this machine at 160 MIPS; Real holds it to 1×. Under unthrottled the two
  coincide.
- **At idle it is low, and that is true.** The denominator is the run loop's time,
  which includes the VBL pulse, event callbacks and the device work they do, not only
  `run_sprint`; an idle guest wakes a thousand times a second for a few thousand
  instructions each, so that fixed cost is most of its awake time and the host's rate
  on that workload is a fraction of what it reaches on a busy user program (10–30
  against 150–200 for the PowerPC translation tier). Excluding the device work would
  take a clock read per sprint, and would measure a quantity no benchmark uses. The
  figure to compare an engine by is a busy guest's, or `tests/bench` and
  `perf-bench.spec.ts`, which measure a defined workload in unthrottled.

What the two do *not* say: neither is "the guest's MIPS", instructions per emulated
second. That is `frequency / CPI × speed × awake share`, follows from the speed figure
and the machine's constants (§3.1.1), and would read the authentic rate in every mode but
unthrottled whatever the host does — which is why it is not shown.

---

### 3.9 Invariants

Enforced by `scheduler_check_invariants` at every API entry/exit:

**Sprint counters:**
- `sprint_burndown <= sprint_total` (at all times)
- `sprint_total == 0` between sprints
- During a sprint `sprint_total` is the sprint's size — or, once a mid-sprint reconcile
  has run, the instructions executed so far (0 if it ran before the first instruction),
  with `sprint_burndown` 0.
- The derived quantities `current_cpu_cycles(s)` and `cpu_instr_count()` are monotonic
  across reconciliation and sprint boundaries.

**Cycle counter:**
- `cpu_cycles` is monotonically non-decreasing.
- `cpu_cycles < 2^60` (sanity bound — ~4.7 million years at 7.8 MHz).

**Event queue:**
- Every event has a type with a non-null callback.
- Non-decreasing timestamps along the list.
- First event's timestamp satisfies the relaxed past bound: `timestamp + CPI >=
  cpu_cycles` (§3.6.2).
- Queue length ≤ `MAX_SANE_EVENTS` (10000) — a loop/corruption tripwire.

**Mode and pointers:**
- `mode` is one of the three enum values (`schedule_paced` / `schedule_unthrottled` /
  `schedule_accelerated`).
- `cpi_eff_x256` is nonzero and never above `(cpi << 8) × 4` (the governor's 0.25×
  floor); `cycle_frac_x256 < 256`.
- The `cpu` seam (`sched_cpu_if_t.run_sprint`) is non-NULL.

**Auxiliary cores (docs/internals/core/cpu/cores.md):**
- Auxiliary-core bursts are ordinary events on the one queue; burst budgets
  are integer functions of cycle deltas (`ratio_x256` + carry), so aux state
  at any checkpoint is a pure function of the frame-unit count and
  `machine.scheduler.run N` stays byte-deterministic with aux cores live.  Aux cores
  never call `scheduler_set_*` and never own an event timestamp's meaning.

These invariants are checked by `GS_ASSERT` / `GS_ASSERTF` (`gs_assert.h`) in debug builds:
a violation is reported with file, line, function and context, the scheduler pauses, and
execution continues — the check is a diagnostic, not a guard. The shipped build
(`GS_FAST`) compiles the checks out. Values read from a checkpoint are validated with real
`if`s instead (`scheduler_restore_saved_ok`, `scheduler_restore_events`,
`scheduler_check_block`): the CPI range, the cycle counter range and the event count
(`MAX_SANE_EVENTS`); a violation refuses the restore. There are no `printf`-based error reports in the
scheduler.

---

## 4. Object-model / shell surface

The scheduler is an object-model citizen (`machine.scheduler.*` paths in the typed shell):

| Path                        | Description                                                |
|-----------------------------|------------------------------------------------------------|
| `machine.scheduler.run [N]`         | Start execution; optionally stop after N instructions.     |
| `machine.scheduler.stop`            | Stop execution immediately.                                |
| `machine.scheduler.mode`            | Pacing mode: `"paced"` \| `"accelerated"` \| `"turbo"` (writable; strict: the legacy aliases are rejected). The host's setting, the same one as `pacing.mode`, reached through the running machine. |
| `machine.scheduler.cpi`             | Per-machine CPI constant; writable as a debug override (1..255). A checkpoint carries it, override included. |
| `machine.scheduler.speed`           | How fast the machine runs against the original (live, §3.8.6): the CPU multiplier in `paced` and `accelerated` (below 1 when the host cannot keep up, above 1 in `accelerated`), the measured emulated-to-host time ratio in `turbo`. Write `0` for auto (adaptive governor) or 1.0 .. 8.0 to pin the accelerated multiplier; the host's setting (`pacing.speed`). |
| `machine.scheduler.speed_auto`      | RO: true while the adaptive governor is choosing the speed (`speed = 0`). |
| `machine.scheduler.min_speed`       | Floor on the governor (0.25 .. 1.0, default 0.25): how far the CPU may slow on an overloaded host; 1.0 never slows it. The host's setting (`pacing.min_speed`). |
| `machine.scheduler.max_speed`       | Cap on the accelerated multiplier (1.0 .. 8.0, default 8): the governor's ceiling, and pinned speeds clamp to it. The host's setting (`pacing.max_speed`). |
| `machine.scheduler.running`         | True while executing (useful for scripts).                 |
| `machine.scheduler.cycles` / `.instr_count` | Cycle / instruction counters.                      |
| `machine.scheduler.events`  | The pending event queue: `{source, event, when, delta, data}` per entry. |

The pacing setting itself is the host's, not the machine's: `pacing.mode`,
`pacing.speed` (0 = auto), `pacing.min_speed` and `pacing.max_speed` are there with
or without a machine -- the page sets `?speed=` through them before it boots anything, and
`--speed=` sets them in headless.  It outlives every machine and is never in a
checkpoint: a machine is built at the default pacing and runs under the host's
from the moment it becomes the active one (`system_install`), a restored one
included.

`machine.scheduler.events` is the quickest way to diagnose a timing issue — it lists each
event's source (the path of the object whose event it is), its name (via the event-type
registry), its absolute timestamp (`when`), its delta from `cpu_cycles` and its `data`
payload.

## 5. Checkpointing

### 5.1 Save (`scheduler_checkpoint`)

Two parts are written:

1. **Plain-data fields** — the nested `struct scheduler_saved` block, written whole via
   `system_write_checkpoint_data` ([scheduler.c](../../../../src/core/scheduler/scheduler.c)).
   A static assert pins its size (40 bytes), so a new field there is a deliberate
   checkpoint-format change.
2. **Event queue** — each event is converted to a checkpoint-friendly form
   (`event_as_checkpoint_t`) with `source_name` and `event_name` strings instead of
   raw pointers: `source_name` is the path of the object whose state the source is
   (`machine_source_key`, set with `scheduler_set_source_key`), `event_name` the name
   the owner registered with `scheduler_new_event_type`: an event cannot be posted
   without a type, so every device scheduling events declares them by name.

Each type carries a **saved** bit, fixed at registration.  A type registered
with `scheduler_new_unsaved_event_type` is never in a checkpoint: its pending
events are left out of a save (they stay queued in the running machine), and a
checkpoint that holds one is refused.  The unsaved types are the ones that are
not the guest's: the scheduler's own `run_stop`, the host input's mouse trace,
and AppleTalk's timers (the network is host-side; a restore is a server
restart, with no transaction in flight).

A class also declares its event types statically, with their saved bits
(`class_desc_t.events`, an `event_decl_t` table): every class whose objects
register an event type has one (the scheduler's `run_stop` and the host
input's `trace` unsaved; the AppleTalk peer's `"*"`, every name unsaved; the
devices' saved).  A class shared by several devices takes its table from what
builds it: the floppy controllers' per type, the PowerPC cores', the sound
cells' (`SOUND_CLASS`), a PCI card kind's (`pci_card_kind_t.events`, given to
the class `card_slot_class_named` makes for it) and the SWIM III cells'
(`swim3_events`, the core's).  The scheduler's `check` turns each pending
event of a file into a fact `event:<name>` on its source's path, and a
restore's validation (`machine_validate`) finds the source's class in the dry
run: an event whose source is no object of the machine, one its class does
not declare (a class without a table declares none), or one its class
declares unsaved is refused there, before the running machine is touched.
A debug build checks the tables against the registrations on every build
(`consistency_events`, beside the dry run's own consistency pass): each type
is in its source's class's table with the same saved bit, and a saved type's
source is an object the dry run lists -- a construct's own nodes through its
build's `made` hook (the ASC's register view, the AV's audio input).

### 5.2 Restore

The scheduler's state and its event queue are the scheduler object's block
(`machine.scheduler`), loaded over the scheduler as built once the whole
machine exists, in any order with the other blocks:

**The scheduler (`scheduler_load`, over the scheduler as built):**

- Plain-data fields are read back into the struct, `total_instructions` and
  `frame_cycles_left` included.  The CPI the block carries is the current one
  (a `machine.scheduler.cpi` override included); the model's CPI is only the power-on
  value the build sets.
- Whether the scheduler was running is not machine state and not in the
  block: a restored machine is stopped, as a built one is, and the caller of
  `checkpoint.load` decides whether it runs.
- Host-timing fields (`previous_time`, `vbl_acc_error`, `host_secs_per_vbl`,
  `host_secs_per_loop`) are re-initialized from the *current* host clock — they do not
  survive a restore.

**The event queue:** every event source has been constructed and has
registered its types by then, so each saved event binds as it is read, by
its source's object path (`machine_source_key`) and event name.  No load
posts or cancels an event: the queue is frozen around the loads
(`scheduler_freeze_queue`).  The queue it loads into is empty: no construct,
connect or load posts an event, and the timers a device runs from power-on
(its first periodic event) are armed by its `power_on`, which a restored
machine does not run.  A non-empty queue at that point is asserted
(`scheduler_queue_idle`) and refuses the restore, so the saved queue is the
whole of what is pending.  The same check runs when a machine is built,
before it powers on.

- It is matched by `(source path, event_name)` against the live `event_types`
  registry.
- A live `event_t` is allocated, pointed at the resolved type, and inserted into
  `cpu_events` via `insert_event_queue`.

An event whose type no source registered, or whose time is already past, fails
the restore: the checkpoint is flagged and the build is discarded; the running
machine was destroyed before the build, so none is left (`machine_shut_down`).
Event types are registered at construction, never on first use.

### 5.3 Checkpoints do not cross builds

A checkpoint is read only by the build that wrote it (the build id gates the
load; [checkpointing.md](../checkpointing.md)), so it never crosses
targets either. VBL is not a scheduler event on any target (§3.8), so no queue
holds a VBL entry.

---

## 6. Testing

- `tests/unit/suites/scheduler` and `esync` cover the event queue, the
  sprint bookkeeping, the invariants of §3.9 and the E-clock sync.
- `pacing-host` runs one guest timeline under the host pacing modes;
  every integration row's goldens depend on the timeline being a pure
  function of the frame-unit count (§3.8.4), and the `perf-*` baselines
  pin the sprint loop's cost.

## 7. Known debts

None recorded.

## 8. See also

- [timing.md](timing.md): the I/O bus cycle penalties and the clock frequencies.
- [cores.md](../cpu/cores.md): the main-CPU seam and auxiliary cores in bursts.
- [checkpointing.md](../checkpointing.md): the checkpoint the scheduler's block is part of.
