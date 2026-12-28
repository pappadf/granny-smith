# Timing Model

This page covers the two parts of the timing model that
[scheduler.md](scheduler.md) does not: the **I/O bus cycle penalties** and
the per-machine **clock frequencies**. Everything else about emulated time is
in scheduler.md, and only there:

| Topic | scheduler.md |
|---|---|
| Cycles as the time base; CPI per machine | §3.1, §3.1.1 |
| Effective CPI, accelerated mode, the governor | §3.1.2, §3.1.3 |
| Sprint model, live "now", reconciling counters | §3.2, §3.4 |
| Instruction atomicity and event overshoot | §3.6 |
| Event structure, scheduling and removal | §2.2, §3.3 |
| Modes and per-target pacing | §3.7, §3.8 |
| Invariants (and how they are checked) | §3.9 |
| Checkpoints | §5 |

In short: emulated time is measured in CPU clock cycles; instructions are not
timed individually but cost an average cycles-per-instruction (CPI) value; and
on top of that base, accesses to slow I/O devices are charged extra cycles in
the memory slow path, invisible to the RAM/ROM fast path. The penalties are
kept in `src/core/scheduler/scheduler.c` and `scheduler.h`, and charged per
window by `src/machines/runtime/board_io.c` from each machine's I/O table.

## 1. Responsibilities & design

Real hardware imposes additional bus wait states when the CPU accesses I/O
devices. For example, on the SE/30, VIA register accesses take ~19-23 CPU
clocks (due to E-clock synchronization) versus 4 clocks for RAM. The emulator
models this through **I/O cycle penalties** — extra cycles charged per I/O
access that are invisible to the RAM/ROM fast path.

### 1.1 The Problem: Sprint Budget Mismatch

Without I/O penalties, each instruction costs exactly CPI cycles, and sprints
are sized to consume a precise cycle budget. I/O penalties break this
assumption: a sprint sized for 400 cycles of work might actually consume 416
cycles if one instruction reads a VIA register (adding 16 penalty cycles). This
would cause the sprint to overshoot the next event.

### 1.2 The Solution: Phantom Instructions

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

## 2. Key types & files

| File | Purpose |
|------|---------|
| `src/core/scheduler/scheduler.h` | Public API: event management, time queries, mode control |
| `src/core/scheduler/scheduler.c` | Sprint loop, event queue, cycle accounting, VBL timing |
| `src/core/scheduler/scheduler.h` | `memory_io_penalty()` and the E-sync inlines, the sprint channel `g_sprint_io` |
| `src/core/memory/memory.c` | Slow-path device dispatch |
| `src/machines/runtime/board_io.c` | The I/O-island dispatch engine that charges each window's penalty |
| `src/machines/glue/glue_io.c` | The GLUE family's window table with its per-device penalty constants |
| `docs/internals/core/scheduler/scheduler.md` | Detailed scheduler internals (sprint model, event lifecycle) |

### 2.1 State and Globals

The penalty mechanism keeps its state in one struct, `sprint_io_t g_sprint_io`
(declared in `scheduler.h`, stored in `scheduler.c`), the single channel between the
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

## 3. Behaviour

### 3.1 Arithmetic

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

### 3.2 Integration with the Memory Subsystem

The penalty mechanism exploits the existing two-tier memory architecture:

- **Fast path** (RAM/ROM): SoA array entry is non-zero. Inline accessor
  returns immediately. No penalty code is reached.
- **Slow path** (I/O devices): SoA entry is zero (set by `memory_map_add()`).
  Dispatches to device handler. The machine's I/O dispatcher calls
  `memory_io_penalty()` with a device-specific penalty value.

Because I/O pages always have zero SoA entries, the penalty mechanism adds
**zero overhead** to the RAM/ROM hot path. The `memory_io_penalty()` inline
function is never even compiled into the fast-path code flow.

### 3.3 Configuring Per-Device Penalties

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

### 3.4 Post-Sprint Accounting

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

### 3.5 Clock Frequencies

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

## 4. Object-model / shell surface

None of its own: the penalties are constants in each machine's window
table, and the clock is the machine profile's `freq`. The scheduler's
shell surface, where emulated time is read and run, is in
[scheduler.md](scheduler.md).

## 5. Checkpointing

The penalty remainder is scheduler state (`io_penalty_remainder` in
`struct scheduler_saved`, the scheduler's block), so a load resumes the sub-slot fraction exactly;
`g_sprint_io` exists only inside a sprint and is never saved. The clock
frequency is a construction parameter.

## 6. Testing

- `tests/unit/suites/scheduler`, `board_io` and `esync` cover the
  phantom-instruction conversion, the window penalties and the E-clock
  sync.
- `pacing-host` runs one guest timeline under the host pacing modes; every
  boot row's goldens depend on the penalties.

## 7. Known debts

None recorded.

## 8. See also

- `docs/internals/core/scheduler/scheduler.md` — Sprint model internals, event queue details, assertion
  strategy
- `docs/internals/core/memory/memory.md` — Memory subsystem architecture, fast/slow path, MMU
  integration
