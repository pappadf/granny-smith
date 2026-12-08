# Timing Model

This document describes how Granny Smith tracks emulated time, including the
relationship between CPU instructions, clock cycles, and scheduled events. The
model applies to all supported machines (Plus, SE/30, IIcx, etc.) though each
machine provides its own clock frequency and per-device tuning parameters.

## Overview

Emulated time is measured in **CPU clock cycles**. The scheduler maintains an
authoritative cycle counter (`cpu_cycles`) that advances as the CPU executes
instructions. All event timestamps, timer deadlines, and host-time
synchronization are expressed in this cycle domain.

Instructions are not timed individually. Instead, the emulator uses an **average
cycles-per-instruction (CPI)** value: each instruction is assumed to cost a
fixed number of cycles. This is a deliberate simplification — real 68000/68030
instructions have widely varying execution times — but it is sufficient for
faithful emulation because the CPI value is tuned to produce the correct
aggregate throughput and the system is not cycle-exact.

On top of this base CPI model, the emulator supports **I/O bus cycle
penalties**: extra cycles charged when the CPU accesses slow I/O devices. These
penalties are applied per-access in the memory slow path and are invisible to
the RAM/ROM fast path.

## Cycles-Per-Instruction (CPI)

Each machine configures **one** CPI constant, a construction parameter of its
scheduler (`scheduler_params_t.cpi`, set by the scheduler's construct with
`scheduler_set_cpi`); `avg_cycles_per_instr(s)` returns it unchanged in
every pacing mode. Because CPI never varies at runtime (short of the
`machine.scheduler.cpi` debug override), the relationship
`total_instructions * CPI == cpu_cycles` holds globally and the guest's
execution timeline is a pure function of the frame-unit count — identical in
the paced and unthrottled pacing modes and on both targets.

Current values: the Plus uses 10 (calibrated against its 7.8336 MHz 68000 —
real hardware sustains ~0.7 MIPS); the 68030 machines use 4 and the 68040
machines 1 (Apple's MIPS ratings read as MHz / MIPS give about 4.0 for every
68030 Mac and 1.14 for the 68040 Quadras; the shared core in
`m68k_board_core_children` picks by CPU model; the AV Quadras also price reads of
cache-inhibited RAM at their DRAM read time, `g_uncached_read_cycles`, which
the ROM's DSP handshake needs, see [dsp.md](../../machines/av/dsp.md)); the
Lisa/Mac XL uses 10 (its video fetch owns every other 400 ns memory slot, so
each instruction takes whole 800 ns bus cycles: the boot ROM's calibrated
"about 5.6 µs" self-test loop is 9.3 cycles an instruction, and at the old 4
its ~20 ms retrace wait lasted under one frame — CPU error 42; see `lisa.c`);
the 601 PDM machines and the Gossamer G3s use 1 and the TNT machines 2 (see
`tnt.c`).

### Effective CPI (the speed governor and accelerated mode)

The sprint arithmetic actually runs on an **effective CPI** in x256 fixed point
(`cpi_eff_x256`). At 1x — unthrottled always, paced and accelerated whenever the
speed in force is 1x — it is exactly `cpi << 8` and every computation below is
bit-identical to the plain integer form. The `accelerated` mode lowers it by the
`machine.scheduler.speed` multiplier (a pinned 1x..8x, or by default the adaptive
governor's pick on a quantized ladder up to `machine.scheduler.max_speed`), so a
frame-unit's fixed cycle budget converts to proportionally more instructions;
and in paced and accelerated alike the governor *raises* it (down to
`machine.scheduler.min_speed`, 0.25x by default) when the host cannot emulate one
frame-unit per VBL period, so the budget converts to fewer instructions and the
frame-units stay on real time — see docs/internals/core/scheduler/scheduler.md
§2.3. Either way the cycle timebase (and thus every cycle-derived peripheral
clock) stays real-time. Guest code that times a hardware signal with an
instruction loop sees the loop shortened too: the Lisa boot ROM's video
self-test (CPU error 42) passes only at 1x, so a Lisa is started in Real
mode and accelerated once the boot ROM has handed over. The sub-cycle remainder of each sprint
(`cycle_frac_x256`) carries in scheduler state, so `cpu_cycles` advances by
exact integers and no fraction is ever dropped. Formulas below are written with
plain `CPI`; read `cpi_eff_x256 / 256` for the general case.

## The Sprint Model

CPU execution is organized into **sprints** — bursts of N instructions executed
without returning to the scheduler. Sprints are the fundamental unit of
work scheduling.

### Sprint Lifecycle

```
1. PLAN      Calculate cycle budget from remaining work and next event
2. SIZE      Convert cycle budget to instructions: N = budget / CPI
3. SETUP     sprint_total = sprint_burndown = N
4. EXECUTE   cpu_run_sprint(cpu, &sprint_burndown)
             CPU decoder loop decrements sprint_burndown per instruction
5. ACCOUNT   executed_cycles = sprint_total * CPI
             cpu_cycles += executed_cycles
             total_instructions += real instructions executed
6. EVENTS    Fire any events with timestamp <= cpu_cycles
```

### Sprint Planning and Events

When a sprint begins, the scheduler calculates how many cycles it can execute
before the next pending event:

```c
cycles_to_event = event->timestamp - cpu_cycles;
cycles_to_execute = min(cycles_to_event, remaining_cycles);
instr_to_exec = cycles_to_execute / CPI;
```

This ensures the sprint ends at or just before the event's timestamp. After the
sprint, `cpu_cycles` is advanced and due events are processed.

### Mid-Sprint Queries

During a sprint, `current_cpu_cycles()` returns the correct "now" including
in-progress execution:

```c
current_cpu_cycles(s) = cpu_cycles + (sprint_total - sprint_burndown) * CPI
```

This is used when device writes trigger mid-sprint event scheduling (e.g., a
VIA timer reload). The scheduler's `reconcile_sprint()` stabilizes the counters
before inserting the event, then the sprint terminates early.

### Instruction Atomicity and Event Overshoot

Instructions are atomic — the emulator cannot stop mid-instruction. When the
cycle budget is not an exact multiple of CPI, the sprint must execute at least
one instruction, potentially overshooting the target by up to CPI-1 cycles.

The scheduler handles this by:

1. Processing all events with `timestamp <= cpu_cycles` (including slightly
   overshot ones)
2. Allowing up to CPI cycles of overshoot in invariant checks
3. Letting event callbacks schedule new events while overshot events remain
   in the queue

## Event Scheduling

Events are the mechanism by which time-dependent hardware behaviour is
modelled: VIA timers, VBL interrupts, ADB polling, sound buffer refills, and
so on.

### Event Structure

Each event carries an absolute cycle timestamp and its **event type**, which
its owner registered once (`scheduler_new_event_type`: source, name, callback)
and keeps as a handle:

```c
struct event {
    event_t *next;              // linked-list pointer (sorted queue)
    uint64_t timestamp;         // absolute cycle count when event fires
    struct event_type *type;    // its source, name and callback
    uint64_t data;              // opaque payload
    uint64_t interval_cycles;   // a periodic's interval
    bool periodic;
};
```

### Scheduling an Event

Events are created via `scheduler_new_cpu_event()`, which accepts a delay in
either cycles or nanoseconds (exactly one must be non-zero). Nanosecond delays
are converted to cycles using the machine's clock frequency (computed in two
parts so the product cannot overflow), and a delay shorter than one cycle
rounds up to one:

```c
cycles = max(1, floor(ns * frequency / 1e9))
```

The event's absolute timestamp is `current_cpu_cycles() + delay_cycles`. The
event is inserted into a sorted linked-list priority queue.

### Event Processing

At the end of each sprint, the scheduler processes all due events:

```c
while (first_event->timestamp <= cpu_cycles) {
    remove event from queue
    call event->type->callback(event->type->source, data)
    // callback may schedule new events
}
```

An event is one-shot unless it was armed periodic (`scheduler_new_cpu_event`'s
optional sixth argument): a periodic re-arms itself inside the scheduler at its
scheduled time plus its interval, before its callback runs, so it never drifts
(scheduler.md §5.2). Other repeating behaviour is the callback scheduling a new
event before returning.

## I/O Bus Cycle Penalties

Real hardware imposes additional bus wait states when the CPU accesses I/O
devices. For example, on the SE/30, VIA register accesses take ~19-23 CPU
clocks (due to E-clock synchronization) versus 4 clocks for RAM. The emulator
models this through **I/O cycle penalties** — extra cycles charged per I/O
access that are invisible to the RAM/ROM fast path.

### The Problem: Sprint Budget Mismatch

Without I/O penalties, each instruction costs exactly CPI cycles, and sprints
are sized to consume a precise cycle budget. I/O penalties break this
assumption: a sprint sized for 400 cycles of work might actually consume 416
cycles if one instruction reads a VIA register (adding 16 penalty cycles). This
would cause the sprint to overshoot the next event.

### The Solution: Phantom Instructions

I/O penalties are converted into **phantom instructions** that consume sprint
burndown slots. A phantom instruction does not correspond to a real CPU
instruction — it represents bus stall time during which the CPU is waiting for
the device to respond (DSACK held by the address decoder ASIC).

When an I/O device handler calls `memory_io_penalty(extra_cycles)`:

1. The penalty cycles are added to a sub-CPI remainder accumulator
2. When the remainder reaches one CPI's worth, a phantom instruction is
   "burned" — `sprint_burndown` is decremented by 1
3. The phantom instruction counter (`g_sprint_io.phantom_instructions`) is incremented

This causes the sprint to end sooner: the CPU executes fewer real instructions,
but the total "slots" consumed (real + phantom) still match the cycle budget.

### Arithmetic

With CPI = 4 and a 16-cycle VIA penalty:

```
Sprint: 100 instruction slots (400 cycle budget)
  Instruction 30: VIA read → 16 extra cycles → 4 phantom instructions
  sprint_burndown reduced by 4 → CPU executes 66 more real instructions
  Sprint ends: 96 real + 4 phantom = 100 slots
  executed_cycles = 100 * 4 = 400 → event fires on time
```

The identity holds: `(real + phantom) * CPI = real_cycles + penalty_cycles`.

When the penalty is not evenly divisible by CPI (e.g., 19 cycles at CPI=4),
the remainder (3 cycles) carries to the next I/O access. Over time, the
accumulator ensures exact long-term cycle accounting with per-access jitter of
at most CPI-1 cycles — the same magnitude as the existing instruction atomicity
tolerance.

### Integration with the Memory Subsystem

The penalty mechanism exploits the existing two-tier memory architecture:

- **Fast path** (RAM/ROM): SoA array entry is non-zero. Inline accessor
  returns immediately. No penalty code is reached.
- **Slow path** (I/O devices): SoA entry is zero (set by `memory_map_add()`).
  Dispatches to device handler. The machine's I/O dispatcher calls
  `memory_io_penalty()` with a device-specific penalty value.

Because I/O pages always have zero SoA entries, the penalty mechanism adds
**zero overhead** to the RAM/ROM hot path. The `memory_io_penalty()` inline
function is never even compiled into the fast-path code flow.

### State and Globals

The penalty mechanism keeps its state in one struct, `sprint_io_t g_sprint_io`
(declared in `memory.h`, stored in `memory.c`), the single channel between the
scheduler, which sets it up and harvests it around every sprint, and the slow
paths that charge a sprint from inside it:

| Field | Type | Description |
|--------|------|-------------|
| `g_sprint_io.penalty_remainder` | `uint32_t` | Sprint-time alias of the scheduler's `io_penalty_remainder`: the sub-slot penalty fraction, **x256 cycles** |
| `g_sprint_io.phantom_instructions` | `uint32_t` | Phantom instructions consumed this sprint |
| `g_sprint_io.cpi_x256` | `uint32_t` | Effective CPI for conversion, x256 fixed point; 0 = disabled |
| `g_sprint_io.burndown` | `uint32_t *` | Points to scheduler's `sprint_burndown` during sprint |
| `g_sprint_io.frac_x256` | `uint32_t` | Scheduler's sub-cycle remainder at sprint start (E-sync "now" reconstruction) |

The scheduler sets `g_sprint_io.cpi_x256` (to its `cpi_eff_x256`), `g_sprint_io.frac_x256`
and `g_sprint_io.burndown` at sprint start and clears `g_sprint_io.burndown`
at sprint end. The remainder lives in the scheduler and is copied into
`g_sprint_io.penalty_remainder` at sprint start and back at sprint end, so sub-slot
fractions carry from sprint to sprint (penalty cycles enter the accumulator
`<< 8`, so fractional effective CPIs convert without loss) but never from one
machine to the next. A penalty charged outside a sprint is ignored.
`g_sprint_io.phantom_instructions` is reset at each sprint start and harvested at
sprint end.

Setting `g_sprint_io.cpi_x256 = 0` disables the entire mechanism. This happens
implicitly when no I/O penalties are configured. Do **not** use it to disable
penalties in one pacing mode but not the other — I/O penalties are part of the
guest timeline, and gating them on the mode would break the one-guest-timeline
property (identical execution in paced/turbo/headless at a given budget).

### Configuring Per-Device Penalties

Each machine defines its own I/O penalty constants. The penalty value represents
**extra CPU clocks per byte access** beyond the CPI baseline (which already
accounts for a RAM-speed bus cycle). For example:

```c
// Extra clocks per byte: total device clocks minus RAM baseline
#define GLUE_VIA_IO_PENALTY  16   // VIA: ~20 avg - 4 RAM baseline
#define GLUE_SCC_IO_PENALTY  2    // SCC: ~6 - 4
```

These go in the board's I/O window table (`src/machines/glue/glue_io.c`), and
the I/O-island dispatch engine (`board_io.c`) passes each window's penalty to
`memory_io_penalty()`. The
16-bit and 32-bit I/O dispatch paths typically delegate to the 8-bit path, so
wider accesses automatically accumulate per-byte penalties (matching real
hardware's dynamic bus sizing for 8-bit devices). For coalesced paths (e.g.,
SCSI pseudo-DMA longword reads), the penalty is multiplied by the byte count
explicitly.

### Post-Sprint Accounting

After a sprint completes, the scheduler separates real from phantom
instructions:

```c
executed_slots = sprint_total;          // real + phantom
phantom = g_sprint_io.phantom_instructions;
real_instructions = executed_slots - phantom;

executed_cycles = executed_slots * CPI;  // correct: includes penalty time
total_instructions += real_instructions; // accurate instruction count
cpu_cycles += executed_cycles;
```

`total_instructions` reflects only genuinely executed CPU instructions.
`cpu_cycles` reflects the full time cost including I/O stalls.

## Scheduler Modes

The scheduler has two **pacing** modes that decide how host wall-clock time
maps to frame-units, plus the `schedule_accelerated` mode, which shares the
paced accumulator and instead tunes the effective CPI (see "Effective CPI
(accelerated mode)" above). The pacing modes are only relevant to the WASM
target — the headless target ignores host time entirely (see
"Target-Specific Pacing" below).

| Mode | Behaviour (WASM target) |
|------|-------------------------|
| `schedule_paced` (default; "Real") | Wall-clock accumulator: one frame-unit per accumulated VBL period, capped at `PACED_MAX_CATCHUP` (4) per host tick. Long-term rate converges to 60.147 Hz on any display refresh rate. On a host that cannot emulate a frame-unit per VBL period the governor slows the guest CPU (effective CPI up, as far as `min_speed`) so the frame-units stay on time. |
| `schedule_unthrottled` ("Max") | As many frame-units as fit in the turbo slice (`scheduler_set_turbo_slice`: 16 ms in web2, whose loop re-enters at once in turbo), or, without one, in `TURBO_HOST_HEADROOM` (70%) of the host loop period — as fast as the host allows. The achieved ratio of emulated to host time is measured per tick and is the mode's speed figure (scheduler.md §10.6). |

Both modes use the same sprint and event machinery, the same per-machine CPI,
and the same I/O penalties. The mode affects how many frame-units a host tick
batches — the guest's execution sequence at a given frame-unit count is
identical in both modes (and matches headless) as long as the governor is at
1x, which it always is in unthrottled and headless, and in paced on a host
that keeps up (or with `min_speed = 1`).

## Target-Specific Pacing

Both targets run the **same** execution model — a sequence of *VBL frame-units*,
each `scheduler_run_frame()`: fire the frame tick (`scheduler_frame`, the board's VBL), then run one
VBL period (~16.63 ms) of guest time. They differ only in **pacing** — how fast
the run loop issues frame-units.

### WASM target: host-clock-driven, real-time pacing

`scheduler_main_loop()` is called from the WASM frontend once per
`requestAnimationFrame` (~60 Hz). Each call measures elapsed host time, decides
how many frame-units to run this tick (per the current pacing mode), and runs
that many via `scheduler_run_frame()`. In `schedule_paced` this keeps the
emulated machine synced to wall-clock (browser render rhythm); in
`schedule_unthrottled` it fills the turbo slice, or 70% of each tick, with
emulation.

### Headless target: unthrottled, one frame-unit at a time

Headless arms no VBL event. Its run loops call `scheduler_run_frame()`
back-to-back as fast as the host allows, yielding between frame-units only for
the heartbeat / daemon-poll (pump) or Ctrl-C / `--max-cycles` (REPL). An
instruction-budget `machine.scheduler.run N` schedules a `run_stop_event` that the inner
`scheduler_run_instructions` clamps to, stopping mid-frame at exactly `N`; no argument runs
until `machine.scheduler.stop`. No `host_time_ms()` feeds guest execution.

Property: a frame-unit is a constant number of instructions with the VBL at its
boundary, so guest state at a given budget is a pure function of the budget on
both targets. Headless makes this directly usable — a fixed `machine.scheduler.run N`
yields identical guest state (and screenshots) every run, regardless of script
shape or where read-only commands like `screenshot` sit. Pacing changes only how
many frame-units a host tick batches and when you observe, never the sequence.

See `docs/internals/core/scheduler/scheduler.md` §10 for the full design.

## Clock Frequencies

Each machine's CPU clock frequency is its profile's (`hw_profile_t.freq`), a
construction parameter of its scheduler (`scheduler_params_t.frequency`):

| Machine | CPU | Frequency | CPI |
|---------|-----|-----------|-----|
| Lisa 2 / Mac XL | 68000 @ 5.09375 MHz | 5,093,750 Hz | 10 |
| Plus | 68000 @ 7.8336 MHz | 7,833,600 Hz | 10 |
| SE/30, IIx, IIcx | 68030 @ 15.6672 MHz | 15,667,200 Hz | 4 |
| IIsi | 68030 @ 20 MHz | 20,000,000 Hz | 4 |
| IIci | 68030 @ 25 MHz | 25,000,000 Hz | 4 |
| IIfx | 68030 @ 40 MHz | 40,000,000 Hz | 4 |
| Quadra 700, 900, 660AV | 68040 @ 25 MHz | 25,000,000 Hz | 1 |
| Quadra 950 | 68040 @ 33.33 MHz | 33,333,333 Hz | 1 |
| Quadra 840AV | 68040 @ 40 MHz | 40,000,000 Hz | 1 |
| Power Mac 6100, 7100, 8100 | 601 @ 60, 66, 80 MHz | profile | 1 |
| Power Mac 7500 | 601 @ 100 MHz | 100,000,000 Hz | 2 |
| Power Mac 8500, 9500; ANS 500, 700 | 604 @ 120, 132, 132, 150 MHz | profile | 2 |
| Power Mac G3 Desktop, Minitower | 750 @ 267.28, 300.69 MHz | profile | 1 |

The frequency is used to convert between cycles and wall-clock time (for
nanosecond-based event scheduling and the `scheduler_time_ns()` query).

## Consistency Invariants

The scheduler enforces these invariants at key transition points:

### Sprint Counters

1. `sprint_burndown <= sprint_total` (always)
2. `sprint_total == 0` between sprints
3. `sprint_total > 0 && sprint_burndown >= 0` during sprints

### Cycle Counter

1. `cpu_cycles` is monotonically increasing
2. All events in the queue have `timestamp >= cpu_cycles`
3. Events are sorted by increasing timestamp
4. Relaxed: first event's timestamp + one instruction (at the larger of the
   authentic and the effective CPI) >= cpu_cycles (allows instruction
   atomicity overshoot)

### Event Queue

1. Every event has a type with a non-NULL callback
2. Queue length is bounded (sanity-checked at 10,000)

## Checkpoint Interaction

The scheduler saves its plain-data fields (`cpu_cycles`, `total_instructions`,
the CPI constant, the I/O remainders, `frame_cycles_left`) to checkpoints; the
pacing — mode, speed, floor and cap — is the host's and is never saved. Event
queues are serialized using registered event type names rather than function
pointers, with a periodic's interval.
(Checkpoint files are gated on an exact build-ID match, so a checkpoint never
crosses builds — pre-two-modes checkpoints with the old three-value mode enum
and dual CPI fields are rejected by that gate, not migrated.)

The checkpointed prefix also carries `total_instructions`, the I/O penalty
remainder and `frame_cycles_left` (where the machine stands in its VBL frame),
so a restored machine continues instruction-for-instruction as the saved one
would have, whatever the restoring process ran before. Sprint counters are
reset to zero.

## Key Files

| File | Purpose |
|------|---------|
| `src/core/scheduler/scheduler.h` | Public API: event management, time queries, mode control |
| `src/core/scheduler/scheduler.c` | Sprint loop, event queue, cycle accounting, VBL timing |
| `src/core/memory/memory.h` | `memory_io_penalty()` inline, penalty globals |
| `src/core/memory/memory.c` | Penalty global definitions, slow-path device dispatch |
| `src/machines/runtime/board_io.c` | The I/O-island dispatch engine that charges each window's penalty |
| `src/machines/glue/glue_io.c` | The GLUE family's window table with its per-device penalty constants |
| `docs/internals/core/scheduler/scheduler.md` | Detailed scheduler internals (sprint model, event lifecycle) |

## See Also

- `docs/internals/core/scheduler/scheduler.md` — Sprint model internals, event queue details, assertion
  strategy
- `docs/internals/core/memory/memory.md` — Memory subsystem architecture, fast/slow path, MMU
  integration
