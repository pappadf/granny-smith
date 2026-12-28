# The AV DSP3210 — board integration

`src/machines/av/dsp.c` binds the AT&T DSP3210, the AV family's floating-point DSP, to the board as a live auxiliary core; the generic core is `src/core/cpu/dsp3210/` ([cores.md](../../core/cpu/cores.md)). Hardware reference: [dsp3210-board.md](../../../reference/machines/av/dsp3210-board.md).

## 1. Responsibilities & design

The DSP runs Apple's real-time kernel out of the ROM on its own core, paced against the 68040 by burst events, with its bus reaching guest physical memory and its reset, doorbell and frame-tick pins wired to the PSC and Singer. Its load is optimistic: it runs external code faster than the hardware does (§3.1).

## 2. Key types & files

| Name | What it is |
|---|---|
| `dsp.c` | the glue: bus hooks, reset, BIO0 doorbell, EXT1 pulse, the burst event, the `machine.dsp` node |
| `step_num`, `step_den`, `carry` | the rational pacing step and its remainder |
| `av_dsp_ext1_tick`, `AV_DSP_EXT1_PULSE_SLOTS` | the frame-tick pin pulse |
| `av_dsp_wire` | the core's host pointers, planted at build and after a load |

## 3. Behaviour/algorithms

### 3.1 Execution

Burst events per the cores.md model, with an exact rational step
(`step_num / step_den`, the profile's `aux_cpus[0].freq` — 66.6667 MHz
Cyclone / 55.5 MHz Tempest — over 4 CKI per instruction times the main
clock, the remainder carried); quantum 4096 main cycles (~102 µs at
40 MHz).  A parked core (reset, or waiti with nothing pending and the
on-chip timer stopped) has no event; wake paths (`reset release, EXT1
tick, timer`) re-arm at +1 cycle and `cpu_reschedule()`, and restart the
budget clock: time spent parked is not granted as budget at the wake.

**The load is optimistic.** One DSP instruction is always one 4-CKI slot,
including instructions that fetch, load or store in external memory. On the
real board a DSP access to DRAM takes 9 CKI for a single read, 11 for a
multiple read, and 8 or 11 for writes, and DRAM refresh stops while the DSP
holds the bus ([dsp3210-board.md](../../../reference/machines/av/dsp3210-board.md)
§3.1). The DSP keeps its code and data in system DRAM beyond its 8 KB
on chip, so the model runs external code about twice as fast as the
hardware. The consequence is a lighter load than the real machine's: the
real-time manager's timeshare measurements come out low, and a task set the
real machine would refuse for lack of processing time is admitted. Function
is not affected, and the boot handshake (§3.3) is tuned at this speed. The
wait states are left out by decision; charging them would be a per-access
cost in the bus hooks, with the Table 2-3 values as board data beside
`uncached_read_cycles`.

### 3.2 Board wiring

(Reference: [dsp3210-board.md](../../../reference/machines/av/dsp3210-board.md)
§3.1 for the bus mastering, §2.5 for the DSP-side addresses, §3.2–§3.5 for
reset and the interrupt wiring.)

- **Bus hooks** — guest-physical through the page table (`memory_phys_*`), the
  PSC-DMA pattern; the CPU MMU is deliberately not in the path.  The
  host decoder never maps the on-chip `$5003xxxx` window (the core
  decodes it internally).  One IO alias: DSP `$F0000000-$F07FFFFF` →
  host `$50800000 | (addr & $7FFFFF)` — the driver's `'phas'` selector
  hands the kernel the PSC sndPhase register as `$F073120C` and the
  sound team phase-syncs through it every frame.  Everything else at
  `$40000000`+ faults → DSP bus-error vector 1 → Apple's own `'xbus'`
  crash dump.  In particular there is **no** device window at
  `$50040000`: that address is only the kernel's hmem heap ceiling
  (kernel data `+$1A8`/`+$1F8`), all FIFO rings live in host RAM via
  `DSPFIFO` records, and anything that lands there is a runaway
  pointer that should fault.
- **Reset lifecycle** — the PSC's `dspOverRun` ($21C) pulse (`av_psc_dsp`,
  which the family's connect joins to the DSP glue): a bit-0 CLEAR
  write releases the DSP (the power-on release finds the latch already
  reading 0 — hardware reset held the chip until then) and starts
  execution at external physical 0, where the RTM's 7-word bootstrap
  waits; a bit-0 SET write ($83/$81) re-holds with a full state clear.
- **DSP→host doorbell** — the kernel's per-message BIO0 toggle (the
  16-bit `bio` write op `%11` on field 0) surfaces through the core's
  BIO callback; the glue latches **PSC L5 bit 0**.  The RTM's `DSPhndlr`
  acks L5IR itself.  The output register is watched regardless of
  `bioc`.
- **Frame tick in** — the Singer engine pulses **EXT1 (vector 15)** once
  per sound frame while `pFrmIntEn` is set (see singer.md); the on-chip
  timer (vector 9) is the kernel's steady-state heartbeat.  The pulse is
  a **4-instruction-slot active-low pin assertion**
  (`av_dsp_ext1_tick`, `AV_DSP_EXT1_PULSE_SLOTS`): PS.IR0/IR1 mirror
  the **live pin level** (1 = negated), which the kernel's boot
  calibration gadget and overrun poll both spin on.  The width is load-bearing in
  both directions — it must outlast the gadget's 2-slot spin but expire
  before its next check ~9 slots later; a 48-slot pulse makes the
  calibration measure a period of 11 ticks, and the install then fails.  A write to `emr`
  with bit 0 set drops the *latched* EXT1 request without taking it
  (the kernel's `r=emr; emr=r|1; emr=r` pulse); the pin level is not
  affected.
- **FRMOVRN** — L5 bit 1 is a level view of the sticky `pdspFrameOvr`
  latch: it re-latches until the host clears the $21C bit itself.

### 3.3 Boot

(Reference: [dsp3210-board.md](../../../reference/machines/av/dsp3210-board.md)
§4.2 for the boot bring-up stages, §4.3 for the steady state.)

During the Enabler's RTM init (~65–90 M instructions into boot):
release → Apple's kernel boots out of the ROM's `'3210'` segments —
stage-1 handshake cell `$18`, then `data+$198` bits 0 **and** 1 (the
three-stage handshake) — StartFrames programs the 24 kHz / 240-frame
cadence and enables L5, the kernel calibrates its frame period against
EXT1 pulses (`data+$1D0` ≈ `$288B1` timer ticks), and the install
(`_DSPDispatch $9A`) admits the standard sound team and registers the
`sdev/'dsp '/appl` "Built-in" output component.  At rest the DSP stays
**alive** — kernel idle loop awaiting frame ticks, `emr == $8000` —
with the sound team resident.  There is no `$81` timeout on a healthy
boot; a failed install (`$F5C8`/`$F5D0`) stops the DSP in its cleanup.  `suite-av` rows `av-dsp-boot` and `av-dsp-determinism` assert
all of this.

**Uncached reads and the boot handshake.**  The `boot` selector's stage-3
poll (`$4099C95C`) waits for `data+$198` bit 1 in a fixed loop of $80000
iterations, five instructions each, reading a page the system maps
cache-inhibited (page descriptor CM = 2).  The kernel takes roughly 85–135 ms
to set the bit, so the loop's cost per iteration decides whether the host
waits long enough.  At CPI 1 the five instructions alone give 65 ms on the
840AV, and the poll would give up, call `stop` and hold the DSP in reset for
the session.  What makes the real loop long enough is the read itself: an
uncached access goes to DRAM, a single read taking 6 bus clocks on the 840AV
and 4 on the 660AV (Apple, *Macintosh Quadra 840AV and Macintosh Centris
660AV Developer Note*, Table 2-3, p. 20).  The boards set
`uncached_read_cycles` to those values; the 040 MMU then keeps cache-inhibited
RAM pages off the read fast path, and the slow path charges the cycles as an
I/O penalty.  That gives the loop 144 ms on the 840AV and 189 ms on the 660AV;
measured headless, the kernel answers after 95 ms and 126 ms.

## 4. Object-model / shell surface

`machine.dsp`: `state` (`reset`/`running`/`idle`/`crashed`), `pc`, `ps`,
`emr`, `pcw`, `sp` (r21), `evtp` (r22), `instr_count`; methods `step(n)`,
`disasm(addr, count)` (prints a listing read through the DSP's own bus
view, so on-chip RAM disassembles correctly) and `frame(addr, count,
before)` — the same `{arch, pc, regs, rows, fpu}` map as
`machine.cpu.frame`, with `arch` `"dsp3210"`, the registers r1..r22, pc,
ps, emr, pcw, dauc and ctr, and the DAU accumulators as `fpu.a`.  The web
Debug view renders it from `capabilities.aux_cpus`.  No `$` aliases.

## 5. Checkpointing

The DSP object's block (`machine.dsp`): the glue's plain-data prefix and
the core's plain-data blob (`DSP3210_CHECKPOINT_SIZE`, including the 64 KB
on-chip window); the burst event is in the scheduler's queue, keyed by the
DSP's path and `"burst"`.  The load plants the core's host pointers again
(`av_dsp_wire`), which are its own.

## 6. Testing

`suite-av`: `av-dsp-boot` (the kernel boots, calibrates, admits the sound team and idles alive) and `av-dsp-determinism`; the sound rows ([singer.md](singer.md)).

## 7. Known debts

**Accelerated boot.**  The DSP's budget is per main-CPU
*cycle* (the step), so under accelerated pacing the 68040 runs more
instructions against the same DSP pace, and the RTM init's handshake
with the kernel is lost: at a pinned 4x or 8x the kernel boots (0.5–1.1 M
DSP instructions) and the host then gives up on it and holds it in reset
for the rest of the session — no sound output or input.  Reproducible
headlessly with `machine.scheduler.mode = "accelerated"; machine.scheduler.speed = 4`
before the boot.  In the browser even 2x loses
it about one boot in three (the kernel runs to exactly 2,199,920
instructions and is reset — the install's failure cleanup).  The browser
AV specs that boot accelerated hold real time until the kernel idles
(`machine.dsp.state` running, `emr` $8000) and accelerate only then.
Two candidate fixes, neither done: a host-side timeout counted in 68040
work, or a DSP whose pace should follow the host's (with the risk that
the frame period it calibrates in timer ticks at boot goes stale when
the speed moves later).

**External-memory wait states are not charged.** See §3.1.

## 8. See also

- [av.md](av.md), [psc.md](psc.md), [singer.md](singer.md)
- [core/cpu/cores.md](../../core/cpu/cores.md) — the auxiliary-core model
