# CPU cores — the module contract

How Granny Smith executes more than one CPU per machine: exactly one
**main CPU** that owns emulated time (a 68K or a PowerPC), plus any number of
**auxiliary cores** — peripheral processors that execute real guest code
but do not control time.  The first auxiliary core is the AV family's
DSP3210 (`src/core/cpu/dsp3210/`, wired by `src/machines/av/dsp.c`;
hardware reference: [dsp3210.md](../../../reference/hardware/dsp3210.md)).

## 1. Responsibilities & design

One rule shapes the module: the main CPU owns emulated time, and every
other core is a clocked consumer of it, run in bursts by an ordinary
scheduler event (§1.1). A core is a standard module behind a small
contract (§3), reached by the scheduler through one seam (§2.1), and a
device gets a core only when the guest can load code into it (§1.2).

### 1.1 Time model

The main CPU keeps exclusive ownership of emulated time:
`scheduler.cpu_cycles` advances only through main-CPU sprint accounting.
Auxiliary cores are clocked consumers of that timeline — they run in
**bursts** driven by an ordinary scheduler event:

```
ratio_x256 = round(aux_freq * 256 / (aux_cpi * main_freq))
budget     = (elapsed_main_cycles * ratio_x256 + carry) >> 8   // carry kept exact
aux_run(core, &budget)            // burn-down ABI, same shape as cpu_run_sprint
if (!aux_is_idle(core)) re-arm at +quantum; else park (zero cost)
```

Bursts live on the one event queue, so the guest timeline stays a pure
function of the frame-unit count — byte-determinism by construction
(scheduler.md §3.9).  Burst atomicity (the aux core runs its whole budget
while the main CPU is between sprints) is safe for every protocol in
scope: they are polled mailboxes and frame-cadence buffers with ≥10 ms
deadlines.  If a protocol ever needs finer interleaving, shrink that
core's quantum.

An idle core — held in reset, or parked in its `waiti`-equivalent with
nothing pending — has no scheduled event and costs zero.  Wake-ups (host
register writes, device interrupts) run through the glue, which re-arms
the burst at the next cycle and calls `cpu_reschedule()`.

### 1.2 When a device earns a core

**A device earns a real core when the guest can load code into it that
we do not control.**  Fixed-firmware devices (Egret, Cuda, COPS, IOPs,
the 8•24 GC) keep their verified behavioral models.  The DSP3210's whole
point is third-party `dspf` modules loaded at runtime — there is no
protocol surface to model; the protocol *is* "execute my program".

## 2. Key types & files

| File | Holds |
|---|---|
| `src/core/cpu/cpu.c`, `cpu.h` | the 68K core object, `cpu_sched_if()` |
| `src/core/cpu/cpu_68000.c`, `cpu_68020.c`, `cpu_68030.c`, `cpu_68040.c` | the 68K decoder instances ([cpu_68020.md](cpu_68020.md), [cpu_68040.md](cpu_68040.md)) |
| `src/core/cpu/ppc/` | the PowerPC main CPU, `ppc_sched_if` ([ppc.md](ppc.md)) |
| `src/core/cpu/dsp3210/` | the DSP3210 auxiliary core |
| `src/core/scheduler/scheduler.h` | `sched_cpu_if_t`, `scheduler_attach_cpu` |

### 2.1 The main-CPU seam

The scheduler holds a `sched_cpu_if_t`
(`ctx`/`run_sprint`/`is_stopped`/`poll_interrupt`, and `run_sprint_probed`
for the debugger: `scheduler.md` §3.4.5) instead of a
`struct cpu *`; `cpu_sched_if()` in cpu.c is the 68K adapter.  One
indirect call per sprint.  This is the seam the PowerPC core
(`ppc_sched_if`, [ppc.md](ppc.md)) plugs into without touching the
scheduler.  A machine's scheduler is built before its main CPU, and the
CPU's construct attaches the seam (`scheduler_attach_cpu`) and registers
its own event types; its destroy detaches it.

A main CPU's `power_on` sets a saved `reset_pending` flag and reads
nothing; the core takes the reset (the 68k's vector fetch included) at the
top of its next `run_sprint` or `poll_interrupt`, and `is_stopped` is false
while it is pending.

## 3. Behaviour

A CPU core is a standard module (opaque struct, `_init`/`_reset`,
checkpoint as POD, object class) with these core-specific requirements:

| Requirement | Contract |
|---|---|
| Interpreter | big-switch decode **or the predecoded executor** (`docs/internals/core/cpu/predecode.md`: a decode cache keyed by host page, plain C handlers — the switch core stays as the reference and the `predecode.enabled=0` fallback).  **Generated code is allowed above them, for performance:** the PowerPC has a translation tier that turns hot guest pages into WebAssembly at run time, compiled by the browser's engine, in the WebAssembly builds only (`docs/internals/core/cpu/ppc/ppc_jit.md`; `jit.enabled` and `jit.supervisor` are on by default there, and native builds have no tier).  The tier exists because the interpreter tiers cannot reach the speed of the PowerPC hardware the emulator models, and it keeps what plain C protects: the translator itself is portable C, it emits portable, engine-validated WebAssembly rather than host machine code, native builds keep running the interpreter tiers, and the predecoded executor stays the tier every translation is verified against (identical guest state at every sprint boundary) and falls back to.  Not for the 68K cores, which already run faster than the hardware they model.  The shared decoder/disassembler template-macro pattern (the 68K's `cpu_decode.h` / `cpu_ops.h` model) is the house style — one guard-free decode tree included by both the emulator (execution `OP_` overloads) and the disassembler (sprintf `OP_` overloads), so the two cannot drift.  Follow it unless the ISA gives a concrete reason not to; the PPC core (`ppc_decode.h`) is the second instantiation of the pattern |
| Execution ABI | `void <arch>_run(<arch>_t *, uint32_t *instructions)` — burn-down counter; returns with it 0 (budget spent) or >0 (went idle) |
| Idle/reset | `<arch>_is_idle()`, `<arch>_reset(...)`, an interrupt-request entry point for external pins.  When guest code polls a pin's *level* (not just its latched request), the entry point must model both — e.g. `dsp3210_ext_pulse(s, vector, slots)` latches the request and asserts the live pin for `slots` of core time, and the status-register pin bits reflect the level, not the latch |
| **Bus access** | **injected at init** (the guest-physical hook pattern of `sonic.h`/`psc.h`).  The core never touches `g_active_*`, `s_page_table`, the MMU, or any sprint-timing global.  On-chip resources (internal RAM, MMIO) decode *inside* the core before the hooks are consulted |
| State | one POD struct, pointers last; checkpoint boundary before the first pointer; hook pointers re-planted on restore |
| **Disassembler** | mandatory, dependency-free, raw words + pc in / text out — linkable standalone (`tools/disasm --arch <name>`) |
| Object class | `machine.<name>` node with register attrs (hex), `instr_count`, `state` (`reset`/`running`/`idle`/`crashed`), methods `step(n)`, `disasm(addr, count)` (prints) and `frame(addr, count, before)` — the `debug_frame_build` map every CPU-like object answers, from a `cpu_debug_if_t` the glue fills in (`arch`, `get_pc`, `disasm`, `regs`, optionally `fpu`), so the web Debug view renders it with no per-core code.  **No `$` aliases** — those stay reserved for the main CPU |
| Logging | its own class gate, `LOG_CLASS(<class>)` (in the glue; the core itself stays I/O-free) |
| Tests | unit suite under `tests/unit/suites/<arch>/` against a mock bus |

Why injected hooks and not the global fast path: aux cores are physical
bus masters (the main CPU's translated, mode-switched view would be
wrong under an MMU), the inline accessors charge I/O penalties against
the in-flight main sprint, private address spaces come free, and a core
then links against nothing — unit tests hand it a 16-line mock bus.

The injected-hook rule is an **auxiliary-core** rule.  A core serving as
the machine's *main* CPU (the 68K, or the PowerPC on the PDM and TNT
machines) is what the global fast path exists for: it
reads and writes through the same inline accessors, gets I/O penalties
charged to its own sprint, and owns the supervisor/user SoA switch.  A
main CPU likewise registers `machine.cpu` and the `$` register aliases —
both reserved for whichever core owns emulated time.

### 3.1 The interpreter loop has exactly one exit

**Rule.** A sprint loop is left by one condition and one only — the burn-down
counter reaching zero. Anything that wants the loop to stop says so by
**zeroing `*instructions` through `memory_end_sprint()`**, which also books
the slots it did not run (`g_sprint_io.unrun_slots`; a bare
`*instructions = 0` makes the scheduler charge for instructions that never
ran, `scheduler.md` §3.4.4), and then does its work either in the
instruction that triggered it or in the epilogue, which runs once per sprint
after the loop closes. No `break`, no second exit test, and above all **no
per-instruction inspection of state that only a rare path ever sets**.

**Why it is a contract and not a preference.** The loop body is the only code in
the emulator that runs tens of millions of times a second, and a conditional
there is not a rounding error. Measured on this tree, callgrind over a 25 M
instruction Plus boot: removing the two deferred-bus-error tests from the 68K
loops took **116.61 → 113.09 host instructions per emulated instruction, about
−3%**. A separate experiment adding a single perfectly-predicted `if` to the
68000 prologue cost **+3.05 host instructions per emulated instruction, +2.24%**
— and two thirds of that was second-order: the extra register pressure spilled
the opcode jump-table base. You cannot estimate this by reading the diff.

**The mechanism already exists.** `g_bus_error_instr_ptr` points at the live
burn-down counter; the memory slow paths, `lisa_mmu.c` and the exception
helpers all zero it through that pointer (`memory_end_sprint`). `OP_STOP_DATA` uses the
same idiom to halt, and the trace arming in `write_sr` uses it to end a sprint
so the next one begins with the new T1 — deliberately, instead of re-sampling
`cpu->trace` per instruction, which measured +2.17% on an SE/30 row.

**The shape for a new exception:**

```c
/* in the op that detects it */
cpu->my_exception_pending = 1;      /* or a global, if the memory layer raises it */
memory_end_sprint(g_bus_error_instr_ptr);  /* the loop's own condition now ends it */

/* in CPU_DECODER_EPILOGUE, once per sprint, outside the loop */
if (__builtin_expect(cpu->my_exception_pending, 0)) { ... }
```

**`break` is not available at all.** The decode tree is a nested `switch`, and
every case already ends in `break;` — so a `break` inside an op macro binds to
the innermost *switch*, falls through to the outer switch's own `break`, and
runs on to the end of the loop body. It cannot leave the loop. That is why the
two ops which do leave early, `OP_UNDEFINED` and `VALIDATE_EA_68030`, use
`continue`: `switch` captures `break` but not `continue`.

**`goto` to a per-exception label is a legitimate alternative**, and on its own
terms a better one than a flag. The label *is* the dispatch, so there is no
flag to store and no test outside the loop — only the detection `if` in the op,
which is irreducible whatever mechanism follows it. It also skips the rest of
the iteration (`pc += 2`, the burn-down decrement), which counter-zeroing
cannot do: zeroing lets the current iteration finish.

Two practicalities if you use it: the label must zero `*instructions` itself,
because the scheduler accounts the sprint by what is left of it; and `goto` leaves the
loop's block scope, so an exception carrying a payload — a fault address — has
to put it in `cpu_t` rather than a local. Payload-free exceptions are where it
is cleanest.

**What does NOT settle any of this is the exit mechanism's own cost.** `break`,
`goto` and counter-zeroing differ only in what happens *after* the decision to
stop; the per-instruction cost is entirely in the **deciding**, and the loop
condition is evaluated every iteration regardless. The theoretical worry about
multiple exits inhibiting loop transforms is weak here — this loop is a 30k-
instruction switch full of calls and memory clobbers that no loop transform was
going to touch. If someone revisits it, measure register pressure rather than
control flow: that is what dominated every measurement behind this rule.

**If the faulting instruction must not complete**, the two are NOT
interchangeable — zeroing the counter lets the current iteration finish, so a
faulting fetch would go on to execute garbage. Even then, do not add a second
test: make a test that already exists carry the information. `ppc_run`'s fetch is the
worked example: it returns false for an ISI, and `ppc_fetch_fill` returns false
for a fetch bus error too (which zeroed the burn-down), so the loop's existing
`continue` ends the sprint and the epilogue delivers the machine check.

**Rare state that has to be decided per instruction can often be decided where
it can change instead.**  The 68K same-PC retry latch (`last_bus_error_pc`)
clears once the CPU runs a user-mode instruction at another PC.  User mode only
begins at a sprint's entry or through `write_sr`, so `m68k_bus_error_latch_settle`
decides it there, with the PC of the next instruction; a return to the latched
PC (the RTE retry) cuts the sprint to that one instruction, and the next
sprint's entry decides again.  Same semantics, no per-instruction test.

**Known deviations**, measured with callgrind:

| site | decoders | status |
|---|---|---|
| `if (!g_bus_error_pending)` guarding the `cpu->ir` / `ir_pc` latch | 68000 (switch core) | **kept**: the alternative, an unconditional latch plus a one-deep shadow f_trap restores, measured worse on the Plus boot (124.50 against 123.52 host instructions per emulated instruction).  The predecoded loop latches from its cached raw word with no test; only its generic step carries the guard |
| `if (cpu->pc & 1)` before the fetch: `m68k_fetch_address_error` (68000) or `m68k_odd_pc_address_error` (68020/030/040) | every switch core | **kept**: the odd-PC address error.  The architected place is the control transfer that computes the target.  The predecoded loop pays nothing for it: its relookup already tests `pc & 1` before any block lookup, and an odd PC reaches only the generic step, which carries the test |

### 3.2 The 68K decoder prologue

The four 68K decoders (`cpu_68000.c`, `cpu_68020.c`, `cpu_68030.c`,
`cpu_68040.c`; the 68020 is [cpu_68020.md](cpu_68020.md)) share
their operand, memory and exception macros (`cpu_decoder_macros.h`) and
differ only in the `CPU_DECODER_PROLOGUE` / `CPU_DECODER_EPILOGUE` around the
`cpu_decode.h` template. The once-per-sprint halves of those are
`m68k_sprint_enter` and `m68k_sprint_exit` in `cpu_sprint.h`, which the
predecoded run loop calls too: `always_inline` bodies specialised on the
including core's `CPU_DECODER_IS_*`, so each core compiles to what it had
when each spelled them out, and
`m68k_hw_reset` is the one double-bus-fault reset. What stays per core is
the per-instruction fetch (the 68000's 24-bit PC mask and `ir` latch,
and each core's odd-PC check). Two details of the per-instruction prologue need more
explanation than fits beside the code.

**Saturating burn-down decrement.** The prologue ends with
`if (*instructions > 0) (*instructions)--;` rather than a bare decrement.
`memory_io_penalty` can clamp `*instructions` to 0 during the opcode fetch
(when an I/O penalty equals or exceeds the remaining burn-down); an
unconditional decrement would then wrap to `UINT32_MAX` and break the
`sprint_burndown <= sprint_total` invariant that `reconcile_sprint` in
`scheduler.c` relies on — on any sprint whose last instruction ended on a
slow I/O access.

**The 68000's prefetch across RESET.** The cores fetch each opcode at the
start of its instruction; they model no prefetch queue. The one place a
68000 program can tell is `RESET`: on the chip the next opcode is already
in the queue when the /RESET pulse goes out, so it runs even if the pulse
changed what its address decodes to. So
`cpu_68000.c` binds `CPU_RESET_INSTRUCTION` (`cpu_ops.h`'s `OP_RESET`
hook): it reads the word after `RESET` before the pulse, and when the word
at that address changed across it, runs the latched opcode through the
one-instruction executor (its extension words are fetched after the pulse,
as the chip's are). Both 68000 executors go through it; no other path pays
anything. The 68020+ cores keep the plain `RESET`: no tested system runs it
from memory the overlay covers (the SE/30 and Mac II restart from ROM).

The compact Macs' System restart runs more than one word after `RESET` out of
the system heap (one `JMP (A0)` in 6.0.5; two compares and branches in 7.1
and 7.5), so their boards do not bring the ROM overlay back for a RESET
instruction at all (`system_reset_cpu_runs_on`,
[compact.md](../../machines/compact/compact.md)); `suite-compact`'s
`*-restart` rows are the regression test.

**Double-fault latch, cleared in user mode only.** A bus error on an
instruction fetch leaves `cpu->last_bus_error_pc` set, so a retry that faults
again at the same PC can be recognised as a true double fault (see
`exception_bus_error`). Only another fetch fault there counts: a data fault at
that PC means the fetch came good and the instruction ran, so it is an
ordinary bus error (the Lisa Office System loads a code segment, whose first
instruction then probes the stack for more room). The latch must be cleared
once the CPU has moved past that PC *in user mode* — otherwise a different
process that later faults at the same virtual address (two execs of A/UX
`/etc/init`, both with crt0 at `$148`) would be flagged as a double fault. It
is deliberately not cleared in supervisor mode: the kernel instructions that
run between the first fault and the RTE retry must not reset the tracking, or
a user retry that faults again at the same PC would be missed. The test no
longer sits in the per-instruction prologue: `m68k_bus_error_latch_settle`
decides it where user mode can begin (each sprint's entry and `write_sr`), as
the "decided where it can change" paragraph above describes.

### 3.3 Deferred bus errors: skip or retry

The emulator never aborts an instruction mid-execution. When a memory
access faults (unmapped page, failed MMU walk, device-signalled bus
error), the slow path latches `g_bus_error_pending` with the faulting
address, zeroes the burn-down counter through `g_bus_error_instr_ptr`,
and returns a default — `$FF` for reads, dropped writes. The faulting
instruction therefore **completes**, and the epilogue raises the
exception once per sprint. A real 68030 instead aborts the bus cycle,
saves full internal state in a Format $B frame, and restarts the
instruction from scratch after the handler's RTE (MC68030UM §7.2).

Because the instruction has already run, the saved PC in the exception
frame decides the semantics, and the two consumers want opposite ones:

| Frame | `saved_pc` | Semantics | Who needs it |
|---|---|---|---|
| Format `$A` | next instruction | **skip** — RTE resumes past the faulting access | ROM bus-error probes (NuBus slot detection): the ROM's handler deliberately advances past the probe |
| Format `$B` | faulting instruction | **retry** — RTE restarts the instruction | OS kernels with demand paging: the handler maps the page and expects the access to complete on restart |

The dispatch is `g_bus_error_is_pmmu` (`memory.h`), set by
`mmu_handle_fault` according to which path produced the fault: a PMMU
table-walk fault — invalid descriptor, supervisor-only, or
write-protected page — sets it true and takes
`exception_bus_error_retry()` (Format `$B`, `cpu->instruction_pc`);
every other bus timeout leaves it false and takes
`exception_bus_error()` (Format `$A`, skip).  Both epilogues (68030 and
68040) dispatch on exactly that flag.

**The retry path makes restart-cleanliness a per-op contract.**  Retry
re-executes the instruction from scratch, so every op that modifies
architectural state before a memory access must undo that state when
`g_bus_error_pending` is set — otherwise the restart runs with
already-incremented registers or committed stack moves.  The mechanism
is staging plus rollback locals (`move_src_an_save_`, `cmpm_ay_save_`,
…), now applied across MOVE src-An, CMPM, ADDX/SUBX, ABCD/SBCD, CAS,
PACK/UNPK, PUSH/POP (SP committed only if no bus error), and MOVEM
(`movem_to_register` stages register updates and bails before touching
registers on a fault).  A new op with a faultable memory access must do
the same.

**No store may run once a fault is pending.**  Two cases reach a store with
`g_bus_error_pending` already set, and the retry repairs neither, because it
restores registers, not memory.  When the operand's own address word lies on
a page that is not resident, its fetch returns all ones and the effective
address is wrong: `MOVEM.L A2-A3,-16(A6)` with the displacement on the next
page would store A2 at A6 − 1, over the saved frame pointer.  And when the
source of `ADDX -(Ay),-(Ax)` faults, a store made from the fill value
replaces the destination the retry has to read.  Every op that stores
therefore tests the flag after its last fetch or read and before its first
store (`write_ea_*`, `STORE_UNLESS_FAULT`, `fpu_store_96`, …).  A push is
exempt: the retry pushes to the same place.  The `cpu_fetch_fault` suite
holds one case per op.

**Data registers are restored centrally.**  An op body that loads a
faulted read into a data register (`MOVE.L <ea>,Dn` and the like) has
stored the fill value by the time the retry is delivered.  That is
harmless only when the register is not also an input to the restart: A/UX
1.1's stdio computes a read size with `MOVE.L $4019E4(,D0.L*4),D0`, the
table page faults, and the restart indexed with `D0 = $FFFFFFFF`
(`read(fd, buf, -12888)` — `chown: unknown user id root`).  So the MMU
fault sites in `memory.c` copy the register file at the first fault of an
instruction (`g_bus_fault_regs`, D0–D7 then A0–A7, through the
`g_bus_fault_regfile` pointer that `cpu_run_sprint()` sets outside the
decoders), and `exception_bus_error_retry()` puts D0–D7 back on the
030 and 040 paths.  The address registers mostly stay with the per-op
rollbacks, which restore pre-instruction values a copy taken at the fault
would undo; the retry takes from the copy only the An writes it can
recognise (a MOVEA/ADDA/SUBA destination, the stack step of RTS/RTD,
LINK and UNLK, and an operand's `(An)+`/`-(An)`).

The retry function detects a **double bus error** the way real hardware
does — not by comparing PCs (legitimate retry loops would false-trigger)
but by checking whether the frame push or vector read itself faulted; a
fault there halts like the real CPU's double-bus-error condition
(MC68030UM §8.3.3).  An earlier design keyed the retry/skip choice on
`VBR != 0` (kernel-installed vector table ⇒ retry); the PMMU-fault
discriminator superseded it because it separates the two cases by cause
rather than by heuristic.

This is a pragmatic reconstruction, not a faithful one: real hardware
aborts mid-instruction with saved pipeline state, while we complete the
instruction and undo its effects op by op.  The per-op staging covers
exactly the state the restart must not see; anything an op fails to
stage is a latent wrong-state bug that only a retried fault exposes.

## 4. Object-model / shell surface

The main CPU is `machine.cpu`, with the `$` register aliases; an auxiliary
core is `machine.<name>`, with the members the contract table of §3 lists
and no `$` aliases.

### 4.1 Machine profile surface

`hw_profile_t.aux_cpus` (sentinel-terminated `struct aux_cpu_slot`
`{name, arch, freq}`) exports `capabilities.aux_cpus` from
`catalog.profile` — the frontend and tests assert cores from data, never
from model names.

## 5. Checkpointing

Each core's state is one plain-data struct, pointers last, saved up to its
first pointer; the injected bus hooks are re-planted on load, not saved. A
main CPU's pending reset (`reset_pending`) is saved. An auxiliary core's
bursts are ordinary scheduler events, so a load resumes them with the event
queue.

## 6. Testing

- Each core has a unit suite against a mock bus: `cpu`, `cpu020`,
  `cpu040` and the instruction suites for the 68K; `ppc`, `ppc_750`,
  `ppc_fpu`, `ppc_mmu` for the PowerPC; `dsp3210` and `dsp3210_disasm`.
- `m68k_vectors` and `ppc_vectors` run the conformance vectors.

## 7. Known debts

### 7.1 The DSP3210 has two decoders

The AV families' DSP3210 is the one core that does **not** follow the shared
decode-tree rule above. `dsp3210.c` and `dsp3210_disasm.c` each carry their own
dispatch; there is no shared DSP3210 decode header.

The duplication is concrete, not notional: `dsp3210_disassemble` and
`exec_insn` carry **36 `case` labels each, in identical order**, behind the
same three-step preamble (`op6 = w >> 26`, then `dsp3210_opcode_is_illegal(op6)`, then
the `w >> 29` DA-class dispatch). `dsp3210_opcode_is_illegal`, `bits()`,
`sext16()` and the CAU register-code map are shared, in
`dsp3210_fields.h`. Four helper pairs
(`dis_da`/`exec_da`, `dis_ca_alu_reg`/`exec_alu_reg`,
`dis_ca_alu_imm`/`exec_alu_imm`, `dis_ca_move`/`exec_move`) and several operand
tables are hand-synchronised. Nothing but the `dsp3210_disasm` unit suite stops
them drifting, and that suite checks agreement after the fact rather than by
construction.

**No ISA reason has been established.** The rule's escape hatch — "unless the
ISA gives a concrete reason not to" — requires one to be recorded, and this
file records none. Until someone examines whether the DA/format encodings
genuinely resist a shared tree, this is **debt, not a sanctioned exception**, and it is written down here so it
cannot be mistaken for one.

## 8. See also

- [scheduler.md](../scheduler/scheduler.md): emulated time and the sprint loop.
- [ppc.md](ppc.md), [cpu_68020.md](cpu_68020.md), [cpu_68040.md](cpu_68040.md): the main CPUs.
- [predecode.md](predecode.md) and [ppc_jit.md](ppc/ppc_jit.md): the faster tiers.
- [dsp3210.md](../../../reference/hardware/dsp3210.md) (reference): the AV DSP.
