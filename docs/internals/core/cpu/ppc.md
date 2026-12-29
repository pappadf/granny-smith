# PPC core — MPC601/MPC604/MPC750 main CPU

`src/core/cpu/ppc/` implements the PowerPC 601, 604 and 750 as a **main CPU** —
the first non-68K architecture to own emulated time.  The module is named `ppc`, not `ppc601`:
the decode tree and register file are architectural 32-bit PowerPC with
model-specific behavior behind `cpu_model` discrimination, exactly the way
`cpu.c` discriminates 68000/030/040.  Three models exist —
`CPU_MODEL_PPC601` (the PDM machines and the 7500), `CPU_MODEL_PPC604` (the
other TNT machines; see "The 604 model" below) and `CPU_MODEL_PPC750` (the
beige G3; "The 750 model").  `ppc_init` takes the model; `ppc_reset`
preserves it.

Execution runs on two interpreter tiers, the switch core (`ppc_run.c`, the
reference) and the predecoded executor (`ppc_pd_run.h`,
[predecode.md](predecode.md) §3.9-§3.10, the default), and in the wasm
builds a third: hot pages translated to WebAssembly
([ppc/ppc_jit.md](ppc/ppc_jit.md); on by default there, kernel code
included).  Little-endian mode and traced code (MSR[SE]/[BE]) run on the
switch core's generic step.

Sources of truth: Motorola/IBM, *PowerPC 601 RISC Microprocessor User's
Manual*, 1995 (MPC601UM/AD) for the 601; *PowerPC 604 RISC Microprocessor
User's Manual*, 1994 (MPC604UM/AD) and *PowerPC Microprocessor Family:
The Programming Environments* (MPCFPE32B, "PEM") for the 604 — cited per
chapter/table in the code.

## 1. Responsibilities & design

Per the cores.md main-vs-aux rule, this core uses the **global fast-path
memory system** (`memory_read_uint32` etc.), owns the supervisor/user SoA
switch (`ppc_update_active_maps`), and registers `machine.cpu` plus the
`$pc $lr $ctr $cr $msr $xer $r0..$r31` aliases.  The sprint ABI mirrors
the 68K decoders: burn-down counter, `g_bus_error_instr_ptr` fault-exit,
deferred fault delivered in the epilogue as a machine check (601UM §5.4.2,
the TEA path).

### 1.1 The (PR, DT)-keyed SoA discipline

Unlike the 68K cores (whose supervisor/user arrays are both filled by the
bus-side MMU), the 601 core splits the two array pairs by ROLE:

- the **supervisor arrays always hold the machine's physical identity
  view** (filled lazily from the claims as pages are touched);
- the **user arrays belong to the MMU front end**, which fills them with
  LOGICAL page mappings as translated user-mode accesses succeed;
- a third pair, the **supervisor-translated arrays** (`ppc_t.sv_read/sv_write`,
  the core's own, kept by `ppc_mmu.c`), holds the same kind of LOGICAL fills for
  supervisor accesses with translation on -- a kernel that runs with
  MSR[DR] set (Mac OS X, Linux, the BSDs, AIX, NT).

`ppc_update_active_maps` selects the user arrays when **both** MSR[PR] and
MSR[DT] are set, the supervisor-translated arrays for MSR[DT] alone (once
they exist), and the identity view in real mode.  Exception entry and `rfi`
stay free: every mode transition is a pointer swap, not an invalidation.  An
access the logical arrays cannot serve (a device page, a watched page, a
store that still owes the PTE's C bit, a refused code page) goes through a
small translation TLB and is handed back physical, with the colliding entry
at that physical page index cleared first (`soa_phys_fallback`, over the
user or the supervisor-translated set -- the logical arrays are indexed by
the physical page number on that path).  A code-page mark strips the supervisor-translated
write entries through `g_mem_extra_write` (memory.h), like the SoA arrays'.
`g_mem_active.user_soa_reserved` (memory.h) tells the generic identity-restore paths
in memory.c to keep their hands off the user arrays.

## 2. Key types & files

The module follows the house decode-template pattern (the 68K's
`cpu_decode.h` model, see [cores.md](cores.md)): one
decode tree shared by the emulator and the disassembler, so the two cannot
drift out of sync and each cross-checks the other.

| File | Contents |
|---|---|
| `ppc.h` | public surface: `ppc_t` (opaque), init/reset/run, sched-if and debug-if adapters, external-interrupt line |
| `ppc_internal.h` | `ppc_t` in its three parts (see "The core's state" below), MSR/XER/vector constants, shared inline helpers (the fused load/store fast path, the interrupt predicate) |
| `ppc_fields.h` | the instruction-field macros and branch-target decode, dependency-free (shared with the standalone disassembler) |
| `ppc.c` | lifecycle, checkpoint, exception machinery (trace included), SPR file, `machine.cpu` object class, `$` aliases |
| `ppc_spr.h` | **the SPR table**: one X-macro row per SPR number (name, what mfspr and mtspr do with it, its `ppc_t` field, privilege, models); `ppc_mfspr`/`ppc_mtspr`'s plain arms, the disassembler's SPR names, the translator's SPR set and the SPR attributes' slots are generated from it, and the `ppc_750` suite checks the rows against the hand-written arms; dependency-free |
| `ppc_decode.h` | **the shared decode tree** — an include-guard-free template configured via `PPC_DECODER_*` macros with one `OP_`-prefixed leaf per instruction; carries the validity rules (BO forms, the reserved fields of the rows that check them, `sc` and its 601-only POWER forms) so both includers agree by construction |
| `ppc_ops.h` | the emulator's overloads: factored bodies (carry/overflow, compares, branch conditions, alignment) + the one-liner `OP_` table |
| `ppc_ops_fp.h` | the FP register-to-register `OP_` leaves (moves, FPSCR moves, compares, arithmetic), included by `ppc_ops.h` and again by `ppc_run.c` for `ppc_execute_fp` |
| `ppc_run.c` | multi-statement instruction bodies (branches, divides, strings), the `ppc_execute` instantiation, the sprint loop, the probed sprint for the debugger (`ppc_run_probed`) and the mechanics the loops share (retire, generic step, machine-check epilogue), the predecoded loop's and classifier's instantiations, and `ppc_execute_fp` (the tree with only the FP leaves live, for the translation tier's FP helper) |
| `ppc_pd_run.h` | the predecoded sprint loop (one function, included once by `ppc_run.c`) |
| `ppc_pd_classify.h` | the decode tree's classifier instantiation: a word to its predecoded entry (T0 id, or the T1 leaf) |
| `ppc_pd_ids.h` | the predecoded tier's T0 ids |
| `ppc_jit.c`, `ppc_jit.h` | the translation tier (runs in wasm builds only; every build compiles it, and the `ppc_jit` unit suite emits and validates its modules natively), see [ppc/ppc_jit.md](ppc/ppc_jit.md) |
| `ppc_jit_diag.c`, `ppc_jit_internal.h` | the tier's diagnostics (`jit.trace`) and its `jit` node; the private declarations the tier and they share |
| `ppc_jit_classify.h` | the tree's fourth instantiation: the translation tier's classifier (`ppc_jit.c`, see [ppc/ppc_jit.md](ppc/ppc_jit.md)); host code, so the `ppc_jit_classify` unit suite runs it natively |
| `ppc_mmu.c` | the 601/604/750 MMU front end: T=1 segments, the 601 BATs and the 604's split BAT files, hashed page table search, the translation caches and their invalidation (see below), and the `machine.cpu.mmu` debug node |
| `ppc_fpu.c` | FP bodies: single↔double conversions, compares, the FPSCR-instruction write rules, and the arithmetic wrappers (writeback/CR1/precise-trap delivery), and the `machine.cpu.fpu` node |
| `ppc_softfp.c/.h` | **the FPU arithmetic kernel**: integer-only IEEE 754 with the full FPSCR status model — pure functions of (operands, FPSCR), dependency-free (the `ppc_disasm` precedent) |
| `ppc_disasm.c/.h` | the second instantiation of the same tree with sprintf-style `ASM(…)` overloads; dependency-free (`tools/disasm --arch ppc`) |

One consequence of the shared tree: invalid forms (invalid BO encodings,
reserved fields set on the rows that check them) take the
illegal-instruction program exception in the interpreter, exactly where the
disassembler prints `.long` — a legitimate deterministic choice for what the
manual calls boundedly-undefined forms. Not every row checks its reserved
fields: `rfi`, `mcrf`, `mtcrf`, `mfsr`/`mtsr` and the CR-logical and compare
rows, among others, execute as if those bits were zero.

### 2.1 The core's state

`ppc_t` (`ppc_internal.h`) has three parts:

- **the processor state**, first: the architected registers and the
  execution state (reservation, nap/doze, the pending power-on reset, the
  held cache lines, the RTC/TB/DEC rebase points).  It is plain data; a
  hard reset zeroes it whole (`memset` up to `wire`) and the checkpoint
  saves it whole (`CHECKPOINT_PREFIX(ppc_t, wire)`);
- **the wiring** (`ppc_wiring_t wire`): what the core was built with and
  what drives it — the model, the profile's PVR/HID1 straps, the time
  binding (`tick_mul/tick_div`), the external-interrupt line's level, the
  object nodes, the scheduler and the decrementer's event.  A reset leaves
  it alone (a reset line does not unbind a CPU from its oscillator or its
  interrupt controller, which reports only transitions); the checkpoint
  carries `ext_irq` after the prefix, and the rest is the build's;
- **the derived state**: the fetch window and fetch TLB, the
  supervisor-translated arrays, the translation tier's `user_wok` shadow,
  the MMU's other caches (`mmu_cache`, allocated with the core), the last
  `rfi` target, the physical-decode generation the translation tier keys
  its real-mode code on, and `ppc_ticks_now`'s carried division.  Per
  core, never saved, rebuilt lazily; `ppc_delete` frees it.  The running
  core's fetch window is worked on in `g_ppc_fetch`, an alias of it that
  `ppc_run` plants (`ppc_fetch_activate`: the previous core's goes back
  into its `ppc_t`), as the memory system works on the active SoA maps;
  `ppc_fetch_window_of(p)` finds a core's window wherever it is.  Behind `p` it
  cost the predecoded loop 2.7-3.9 % more host instructions per guest
  instruction on the 604 and 750 bench rows (its register allocation).

Every core keeps its own state and caches (the `ppc` unit suite runs two
at once); the only process-global is `g_ppc_fetch`, the alias of the
running core's window.  The translation tier is the other exception: its
regions and module table are the tier's own (one per process), keyed to
the core they were made for and dropped when another one enters.

## 3. Behaviour

### 3.1 Trace

MSR[SE] (single-step) and, on the 604 and 750, MSR[BE] (branch trace) are
delivered by the generic step (`ppc_step_traced`, `ppc_trace_check`):
after an instruction that started with either bit set and completed
without an exception, the core takes the trace exception with SRR0 at the
next instruction — $02000 on the 601 (its run-mode/trace vector, 601UM
§5.4.12), $00D00 on the 604 and 750 (PEM §6.4.11).  Not traced: `rfi`, an
instruction that took an exception (every exception entry clears SE and
BE), an instruction that cleared SE (601UM §5.4.12.1: trace mode ends at
once), and on the 750 `isync` (750UM §4.5.11).  BE traces every branch,
taken or not.  SRR1[0-15] is clear on the 601 and the 750; on the 604 it
describes the instruction (604UM Table 4-10: bits 0-2 = 010, a load, a
store, `lswx`/`stswx`, an `mtspr` to SDR1/EAR/HID0/PIR/a BAT or a
segment-register move, a taken branch).  The predecoded loop runs traced
code on the generic step, as it does little-endian code, and the
translation tier declines it.  No fetch window is valid while either bit
is set (every MSR write flushes it, and the traced step leaves none), so
the generic step's window hit, its common case, needs no test of them: the
trace path starts where the window misses.  (Testing the MSR on every step
instead cost 2-4 % host instructions per guest instruction on the bench
rows.)  IABR and DABR are stored only.

### 3.2 MMU

`ppc_mmu.c` implements 601UM Chapter 6 with the 601's own quirks:

- **Order**: the segment's T bit decides first — a T=1 segment PREVAILS
  over any matching BAT (Table 6-10, opposite of the later architecture) —
  then the 4 unified 601-format BATs, then the hashed page table.
- **T=1 segments translate data accesses even with MSR[DT]=0** (§6.5.2) —
  how HWInit reaches RAM and I/O "untranslated", and why the SR5-toggle
  flash-probe aliasing works.  A per-CPU `sr_t_mask` keeps that check off
  the translation-off fast path.  BUID $07F is memory-forced
  (PA = SR[28-31] ‖ EA[4-31], protection bypassed); other BUIDs model the
  failed bus reply as the 601-only $00A00 exception (SRR0 = following
  instruction, DSISR unchanged), with atomics taking a DSI (DSISR bit 5)
  and FP load/stores the alignment exception per §6.10.
- **HTAB search** per §6.9/Figure 6-19: 19-bit hash, primary + secondary
  PTEG, 8 PTEs each.  R is set even on protection violations (§6.8.4);
  C only on permitted stores — and both are written back to the in-RAM
  PTE, which the PDM nanokernel depends on (it harvests C bits from
  evicted PTEs to maintain the 68k page-descriptor Modified flags).
- **Exact fault images**: DSI DSISR bit 1 not-found / 4 protection /
  6 store, DAR = EA; ISI SRR1 = $40000000 for an HTAB miss (bit 1 only
  — the nanokernel's InstStorageInt masks $40200000, but with
  `andis.`/`beq`, so either bit satisfies it, while Copland's
  GetFaultInformation counts bit 10 among its hard-error bits
  $10200000 and would panic on a plain page fault), $08000000 for
  protection, and NO bits for a T=1 fetch (Table 6-3 footnote).
  Translation runs before any register writeback, so a faulting update
  form leaves rA untouched.
- **Invalidation**: `mtsr`/`mtsrin`/BAT/SDR1 writes invalidate ONLY on a
  value change — the nanokernel reloads identical values wholesale on
  every space touch (SetSpace), and change-triggered invalidation makes
  that free.  `tlbie` invalidates by congruence class (EA[13-19] mod 128,
  Figure 6-15) — exactly the granularity the kernel's FlushTLB loop
  assumes.  `dcbz` takes the alignment exception on W=1/I=1 mappings and
  is a no-op in non-memory-forced T=1 segments.  On a cacheable mapping of
  a device page it holds the zeroed line instead of writing it, as the
  cache does: the guest's stores fill it, and `dcbst`/`dcbf` (or an
  eviction) send it to the device as one burst; `dcbi` drops it
  ([memory.md](../memory/memory.md), "Cache lines held over devices").
  With no cache to act on, `dcbst`, `dcbf`, `dcbi` and the 604's `icbi`
  still translate their address and check protection, `dcbi` as a store
  and the rest as loads (PEM Table 4-32, §5.3.3; 604UM §3.8), so an
  unmapped address is a DSI as it is on the hardware; a direct-store
  segment makes them no-ops.  The 601's `icbi` is a no-op without even
  the translation (601UM, `icbi`).
- **Caches**: the user and supervisor-translated SoA fills (tracked per
  256 MB segment, so invalidation is proportional to fills and a
  segment-register write drops only its own segment's -- Mac OS X switches
  SR0-3 on every trap), a 256-entry direct-mapped translation TLB for
  the non-SoA paths, and a fetch window + 256-entry fetch TLB holding
  instruction-page host pointers and, per entry, the page's predecoded
  block.  A segment-register write that changes the value (`ppc_set_sr`;
  rewriting the same value is free) zeroes that segment's fills and scans
  both TLBs for its entries, and drops the fetch window.  The per-segment
  fill lists hold up to 2048 pages (`PPC_SEG_TRACK_MAX`); an overflowed
  segment is zeroed whole.  On the Mac OS X 10.1 boot (2.13 M full
  invalidations before; SR0-3 change about 464 K times each) the segment
  scoping took native from 90 s to 78 s, and the supervisor-translated
  fills to 59 s (Node predecoded 140.6 s → 89.7 s).  A single global fill
  list was tried and dropped (each `mtsr` walked thousands of entries: 84 s
  against 78 s), as was tagging translation-TLB entries with their
  segment-register value at fill so `mtsr` need not scan (no gain: the
  scans are about 2.3 % of the Mac OS X warm round, and the fetch TLB
  would keep its scan anyway, because translated code reads its entries).
  An MSR write drops only the window, never the fetch TLB.  All of it is
  per core, in the derived part of `ppc_t` (the fetch window -- the running
  core's aliased in `g_ppc_fetch` -- and TLB, the supervisor-translated
  arrays) and the `ppc_mmu_cache_t` beside it (the translation TLB, the
  fill lists) — outside the checkpointed state (host
  pointers in the stream would break checkpoint byte-determinism) — and
  rebuilds lazily after restore.
- **Debug surface**: `machine.cpu.mmu.translate(ea, [supervisor], [fetch])`
  returns `{phys, valid, via, access}` (`via` is identity / bat / segment /
  page); `walk` adds the steps — the segment register, the BAT file and each
  PTE group, in the model's order — recorded by `xlate` itself through its
  `xl_debug_t` argument; `map` lists the mapped runs of the current context;
  `descriptor` decodes PTEs, reversing the hash to each entry's `ea`; and
  `machine.cpu.mmu.peek(ea, [size], [space])` reads logical (the default,
  through the data-side translation) or `space="physical"`.  All are
  side-effect-free (no R/C), with the same signatures and shapes as the 68K
  and Lisa `machine.cpu.mmu` nodes
  ([debug_mmu.md](../debug/debug_mmu.md)).  They follow the live
  MSR[IR]/MSR[DR]: with translation off a logical address is the physical
  one, and `translate`/`walk`/`map` say `translation = "off"`
  (debug_mmu.md §3.4).  `machine.memory.peek` on these machines is
  PHYSICAL unless given `space="logical"`, which reads through the same
  data-side translation (the `gs.mem`/`gs.pstr`/`gs.cstr` template
  helpers read that way, #506).  The debug-if `translate` hook feeds `machine.debug.mac`, so
  the 68k world's logical memory reads normally on PDM.  Limitation:
  logical-address memory logpoints on translated pages degrade (the slow
  path sees the physical address) — use physical logpoints on PDM.

### 3.3 Implemented: the integer core

- Full integer ISA including the POWER-architecture holdovers the 601
  retains (`abs clcs div divs doz dozi lscbx maskg maskir mul nabs rlmi
  rrib sle sleq sliq slliq sllq slq sraiq sraq sre srea sreq sriq srliq
  srlq srq`) and the MQ register.
- Exception model: vectors, SRR0/SRR1 per the chapter-5 register-settings
  tables, MSR mutation (EE/PR/FP/FE0/SE/FE1/IT/DT cleared; ME/EP kept),
  `rfi`, `sc`, program (illegal/privileged/trap), FP-unavailable,
  level-sensitive external interrupt, alignment per §5.4.6 (page-crossing
  rules under MSR[DT], 256 MB rules otherwise, string/multiple and lwarx
  cases) with the Table 5-13 DSISR encoding.
- SPR file with the 601 asymmetries: RTC read SPR 4/5 vs write 20/21,
  the POWER user-level DEC read (SPR 6), `mftb` illegal, invalid SPRs as
  no-ops, privilege gating.
- FPR file with load/store conversion in deterministic code (NaN payloads
  never pass through host FP arithmetic — WASM byte-determinism), FP
  moves/compares/FPSCR ops.

### 3.4 FPU arithmetic — `ppc_softfp.c`

The datapath is an **integer-only IEEE 754 kernel** ("software floating
point"): significand arithmetic, rounding decisions, and every FPSCR
status bit are computed in integer code, so results and status images are
byte-identical on native and WASM hosts *by construction* rather than by
auditing host-FP corner cases.  (This deliberately goes one step past
"host doubles for the arithmetic", because the
FR/FI/OX/UX flags and the directed rounding modes need exact knowledge of
the infinitely precise result anyway; once that machinery exists, host
doubles are redundant as the implementation and become the test *oracle*
instead: `tests/unit/suites/ppc_fpu` compares ~290k randomized cases
against host IEEE arithmetic, and its corpus digest is diffed between the
native and emcc/node builds by `make wasm-check`.)

Shape: `sf_unpack` → exact significand arithmetic (`sf_add`/`sf_mul`/
`sf_div`/`sf_madd` — the madd family carries the architecture's full
106-bit fused intermediate, 601UM §2.5.1.1) → `sf_round_pack`, which owns
denormalization, tininess-before-rounding, the per-mode disabled-overflow
results, and the ±1536/±192 trap-enabled exponent wraps (§5.4.7.4/5).
Alignment uses the Berkeley jamming discipline (≥10 guard bits under the
round position make the jam bit provably harmless).  The instruction
surface applies the §5.4.7 action lists: NaN selection frA→frB→frC with
high-bit quieting, VE/ZE suppression (frD and FPRF untouched, FR/FI
cleared), FX only on 0→1 transitions, FEX/VX always derived and never
writable, and the FEX & MSR[FE0|FE1] program exception delivered
precisely (SRR0 = the causing instruction, SRR1[11]; the 601 ORs FE0/FE1).
An `mtmsr` or `rfi` that turns FE0/FE1 on from 00 while FEX is already set
takes the same exception with SRR0 at the next instruction (PEM §6.4.7;
601UM Figure 5-1, footnote 2), SRR1[15] set on the 604/750 and clear on
the 601 (601UM §5.4.7).  The powerpc-test reference model applies the
same rule, so its `mtmsr` and `rfi` vectors list the FPSCR as read.
`fctiw[z]` stores the 601's `$FFF80000` high word and leaves FPRF
untouched (architecturally undefined — deterministic choice).  Corner
cases whose full RTL lived in the manual's absent Appendix F are marked
AUTHORITY-PENDING in the kernel and the suite: frsp/single-op NaN payload
truncation, fctiw's rounded-result VXCVI boundary, and the FR
magnitude-increment reading.

`machine.cpu.fpu` exposes `fpscr` and `fpr0..fpr31` (raw 64-bit
patterns); its registration is what flips the machine-capabilities `fpu`
bit for the PDM profiles.

### 3.5 Implemented with the PDM family

- **RTC/DEC time derivation** (`ppc_bind_time`): RTCU/RTCL/DEC derive from
  `scheduler_cpu_cycles` at exactly 7.8336 MHz-equivalent via the reduced
  rational 7,833,600/freq — a hard constraint (HWInit measures
  the CPU clock against DEC and snaps within ±1/1024; the derivation must
  be exact over any interval, not on average).  RTCL advances 128 units
  per tick and rolls into RTCU at 10⁹; DEC decrements 128/tick, with the
  sign-transition latched by a scheduler event (`ppc.dec`) and taken when
  MSR[EE] allows.  Unbound (unit tests) the SPRs are static state.
- **Translation**: superseded by the MMU front end — see "MMU" above.  The 601-format BAT layout (BLPI/PBN/BSM, V+BSM in
  the LOWER register, WIM/Ks/Ku/PP in the upper — NOT the later
  architecture's layout) and the T=1 memory-forced segments landed here.
- **601 branch folding**: `b`/`bc`/`bclr`/`bcctr` retire in zero sprint
  slots (they issue to the branch unit in parallel on real silicon) —
  required for HWInit's timed 8-addi+`bdnz` loop to measure CPI 1.0
  exactly.  Two exclusions: a branch to itself burns a slot (a `b .` spin
  cannot stall the sprint), and the last budget slot never folds, so
  a one-slot step runs one instruction.
- **The debugger's probes**: while a breakpoint or a PC logpoint is
  enabled the scheduler runs `ppc_run_probed` in place of `ppc_run`: the
  predecoded loop over the same sprint, with `debug_break_and_trace` before
  every instruction an instrument may fire at, folded branches and their
  targets and an exception handler's first instruction included.  The sprint is
  not cut to one instruction, where no branch would fold: the guest folds the
  same branches and takes the same interrupts at the same instructions with and
  without the instrument (`scheduler.md` §3.4.5;
  `tests/integration/debug-inert`).  The rest of the code runs predecoded and
  translated as ever ([predecode.md](predecode.md) §3.17).  Memory logpoints and
  watchpoints need no probe and leave every tier running.

### 3.6 The 604 model

`CPU_MODEL_PPC604` is a bounded delta over the shared machinery — decoder
template, softfloat kernel, exception plumbing, sched-if/debug-if, SoA
discipline all carry over untouched.  It is live on the TNT family's 604
machines (pm8500/pm9500 and the Apple Network Server; the DSP3210/601
precedent).  The deltas, each keyed on `cpu_model`:

- **Holdover rejection**: every POWER holdover, MQ (SPR 0), the RTC SPRs
  (4/5/20/21), the POWER DEC read (SPR 6) and HID1 take the illegal
  program exception.  The decode tree stays model-blind; the leaves
  decide (`M601()`/`M604()` guards in `ppc_ops.h`).
- **Time**: TBL/TBU replace the RTC — read via `mftb`/`mftbu` (xo 371,
  user-readable), and through `mfspr` 268/269 too, which the 60x decodes
  as the same read (IBM's OS/2 PowerPC boot loader uses that form),
  written via SPR 284/285 (supervisor), stored in the
  same `rtcu/rtcl` slots at their rebase instant.  DEC decrements once
  per timebase tick.  `ppc_bind_time(p, s, freq_hz, tick_hz)` takes the
  tick rate explicitly: 7,833,600 on the 601 (PDM), bus/4 on the 604.
- **MSR**: adds POW, BE, PM, RI, and the little-endian pair ILE/LE.
- **Nap/doze** (604UM §1.4, 750UM §10.2): an `mtmsr` that raises POW stops
  the core until an asynchronous interrupt -- on the 604 POW alone naps; on
  the 750 it enters the HID0-selected mode, and only DOZE and NAP are
  honoured (SLEEP also stops the time base, which the model derives from
  the scheduler clock).  `ppc_check_power_mode` ends the sprint there with
  the PC past the `mtmsr`, the scheduler adapter's `is_stopped` reports
  `dozing`, and the scheduler sleeps emulated time to the next event (the
  decrementer is one) exactly as for the 68K's STOP; exception entry
  clears it.  Mac OS 9 idles this way on the G3.  Exception entry keeps ME/EP/PM/ILE, clears
  the rest, and REPLACES LE with a copy of ILE; `rfi` restores MSR[16-31]
  only (POW and ILE survive).  The 601 masks ILE/LE off (its Macs never
  leave big-endian).
- **Little-endian mode** (PEM §3.2.2; 604UM §4.5.6): with MSR[LE] set the
  core does what the silicon does — no byte reordering, only address
  munging.  Every data EA has its low three bits XORed with 7/6/4 for a
  byte/halfword/word (`ppc_le_ea`), a doubleword FP transfer becomes two
  munged word accesses with the high word at the higher LE address
  (`ppc_le_ld64/st64`), and instruction fetch munges like a word load
  (`g_ppc_fetch.le_xor`, refreshed on every refill — every MSR write
  flushes the window).  Memory therefore holds the LE program's image with
  each doubleword byte-reversed (code: the two words of each doubleword
  swapped).  Any access that is not naturally aligned, and every
  lmw/stmw/lswi/lswx/stswi/stswx, takes the alignment exception with DAR
  = the architected EA; update forms write back the unmunged EA.  Device
  registers see the munged address like RAM does — the guest compensates
  itself (Apple's Open Firmware `ar-rl@` is `little? if 4 xor then xl@`).
  First user: the Apple Network Server's NT-era Open Firmware
  (`little-endian? true` after the pe-loader's forced reboot; hardware
  reference: [ans.md](../../../reference/machines/ans/ans.md)), which
  pair-swaps and byte-reverses its own dictionary in place before flipping
  MSR[LE], then loads the PowerPC-LE `VENEER.EXE` ([bandit.md](../../machines/tnt/bandit.md) §3.3).
  On that machine the *bridge* carries the other half of the trick: Bandit
  reverses its byte lanes for everything downstream (its `$50` mode-select
  endian bit), so the CPU's address munge and the bridge's lane reversal
  cancel and a little-endian client reaches PCI with plain loads and stores
  — see "Bridge byte-lane reversal" in docs/internals/core/peripherals/pci.md.
- **MMU**: the ARCHITECTED BAT format (BEPI/BL/Vs/Vp upper,
  BRPN/WIMG/PP lower; blocks 128 KB–256 MB; PP-only protection) with
  four SPLIT pairs each way — fetch consults the IBATs (`batu/batl`),
  data the DBATs (`dbatu/dbatl`, SPR 536-543).  BATs take precedence
  over the segment; T=1 is consulted only after a BAT miss, and MSR[DR]=0
  is true real addressing mode (no segment consult — `sr_t_mask` stays
  zero).  The HTAB search is byte-identical to the 601's.  `tlbie`
  invalidates by EA[14-19] (64 classes, 604UM §5.4.3.2); `tlbsync` is a
  supervisor no-op (invalidation is synchronous here).
- **Fault images**: ISI HTAB miss sets SRR1 bit 1 alone ($40000000);
  direct-store fetches set SRR1[3]; direct-store data accesses take a DSI
  with DSISR bit 0 (bit 5 for lwarx/stwcx./eciwx/ecowx) — there is no
  $00A00 vector.  The trace vector is $00D00 (see "Trace" below) and
  $00F00 is the (never firing) performance monitor.  A TEA machine check sets SRR1[13],
  zeroes SRR1[30], and clears MSR[ME] (604UM Table 4-8).
- **Alignment** (604UM §4.5.6): only FP loads/stores, lmw/stmw,
  lwarx/stwcx. and eciwx/ecowx require word alignment; every other
  misaligned access is split by hardware — `ppc_scalar_gate` performs a
  translated page-crossing access byte-wise, since the two pages need not
  be physically adjacent.  `dcbz` additionally faults with the data cache
  disabled (HID0[17] clear — the HRESET state) or locked (HID0[19]).
  The string rules stay 601-shaped on both models (implementation-
  specific per the PEM; ladder-observable).
- **SPR file**: undefined SPR numbers trap (the 604 fully decodes the
  field — 604UM §4.5.7) where the 601 no-ops; MMCR0/PMC1/PMC2/SIA/SDA are
  supervisor read-zero/write-ignore stubs; PIR/DABR/IABR/HID0 are
  store-and-readback.  Reset state: MSR = $00000040 (HRESET sets only
  IP), PVR = $00040103 (the kernel keys on the $0004 half; the revision
  is a chosen constant), HID0 = 0.
- **Optional FP** (PEM pages): `fsel` (no FPSCR effects; −0 counts as
  ≥ 0, NaN selects frB), `stfiwx`, and the estimates `fres`/`frsqrte`.
  The estimates are implementation-defined within architected envelopes
  (2⁻⁸ / 2⁻⁵ relative); this model's documented constants are the
  correctly-rounded single quotient 1.0/frB (through the integer div
  kernel) and the round-to-nearest of a 62-bit-truncated integer-sqrt
  reciprocal (relative error < 2⁻⁶¹).  Both report only their architected
  FPSCR effects — never XX; FR/FI ("undefined") read cleared.  `fsqrt`
  remains illegal: the 604 does not implement it.
- **Superscalar timing is not modeled**: the 604 keeps the sprint model
  and 601-style branch folding, for the same determinism-and-measurement
  reasons as the 601.  The TNT scheduler counts two cycles per
  instruction (`tnt.c`) and the Gossamer one counts one (`gossamer.c`);
  for the 267 MHz G3 that sets a real-time pace of about 267 M
  instructions a second.  Both are modelling choices, not measurements,
  so "times a real G3" comparisons are relative to this model.
- **Object model**: `machine.cpu` adds `dbat0u..dbat3l` and `tbu`/`tbl`
  (aliases of the rtcu/rtcl storage); the members are static per class,
  so they exist — inert — on the 601 too.
- **Disassembler**: the union of the models decodes; `is_power` flags the
  601-only encodings, `is_604` the 604-class ones, and
  `ppc_disassemble_model(word, addr, 601|604|750, out)` applies one model's
  validity view: `.long` for the other model's exclusives and for an
  `mfspr`/`mtspr` of an SPR the 604 or 750 lacks (the SPR table's model
  column), matching the runtime trap and `objdump -m powerpc:<model>`; the
  601 no-ops such an SPR, so it prints the number.  `tools/disasm` grows
  `--arch ppc604` (`ppc`/`ppc601` keep the 601 view).

### 3.7 The 750 model

`CPU_MODEL_PPC750` (the beige G3, `src/machines/gossamer/`) is the 604
model plus the 750's implementation registers; `ppc_is_604` is true for it
and `ppc_is_750` keys the deltas (MPC750UM Tables 2-48/2-49):

- **Reset state**: MSR = `$40`, PVR from the board profile (`$00080202`,
  rev 2.2, by default), HID0 = L2CR = 0, DEC all-ones.
- **HID1** (SPR 1009) is the read-only PLL_CFG image the profile supplies
  (`ppc_set_identity`); `mtspr` to it and to PVR are no-ops.
- **HID0**: ICFI/DCFI self-clear.
- **L2CR** (1017): stored bits with L2IP read-only.  Any 0→1 transition of
  L2I starts a global invalidate whose L2IP stays set for a fixed cycle
  count — the handshake the boot program spins on (MPC750UM §9.1.5).
- **Thermal assist** (THRM1-3): TIV goes valid after a V=1 threshold with
  THRM3[E]; TIN compares the threshold against a fixed 40 °C.
- **ICTC, MMCR0/1, PMC1-4, SIA** store and read back; the user-mode
  mirrors 936-942 read from user mode and are not writable.
- **Absent on the 750**: PIR (1023), SDA (959), `tlbia` and `fsqrt` take
  the illegal-instruction program exception.

One rule is not 750-specific but was found on it: an `mtdec` that turns
DEC bit 0 from 0 to 1 latches the decrementer request, as the counter's
own transition does; any other `mtdec` clears a latched one.  The Mac OS 9
NanoKernel re-posts an expired DEC with exactly that pair of writes.

`tests/unit/suites/ppc_750/` pins every item above.

## 4. Object-model / shell surface

- `machine.cpu` is the core, with the `$pc $lr $ctr $cr $msr $xer
  $r0..$r31` aliases of the main CPU ([cores.md](cores.md)).
- `machine.cpu.mmu` is the MMU debug node (`translate`, `walk`, `peek`, …;
  §3.2), and `machine.cpu.fpu` the FP register file (`ppc_fpu.c`).

## 5. Checkpointing

The processor state, the first part of `ppc_t`, is saved whole
(`CHECKPOINT_PREFIX(ppc_t, wire)`), followed by the external-interrupt
line's level (`wire.ext_irq`); the rest of the wiring is the build's. The
derived state (the fetch window, the translation caches, the
supervisor-translated arrays) is never saved and is rebuilt lazily after a
load (§2.1).

## 6. Testing

- `tests/unit/suites/ppc_vectors/` — the [powerpc-test](https://github.com/pappadf/powerpc-test)
  smoke tier (`third-party/powerpc-test`) replayed through its own
  reference runner with this core as the runner's `custom` backend: 206
  encodings, 1132 vectors, four randomized replays each.  Inputs are
  SPARSE, so every unlisted register is randomized on every replay and the
  read set and write set are checked for free — an instruction that
  consults a register it should not, or writes one it should not, fails
  almost surely.  Vectors assert conformance to the powerpc-sail formal
  model, not to silicon; disagreements are adjudicated against the 601UM.
  The tier replays TWICE: once as the 601 (every file), once as the 604
  with the model-divergent mnemonics filtered (POWER holdovers,
  mfspr/mtspr/mtmsr/rfi, the word-alignment classes, dcbz) — the shared
  ISA must replay bit-identically under both models.
- `tests/unit/suites/ppc/` — directed semantics tests from the chapter-10
  RTL, the place where a manual-cited rule gets pinned (`test_conformance_regressions` restates
  every rule the vectors caught).  Executed words are cross-checked against
  the disassembler so encoder typos cannot agree with decoder typos.
  A `test_604_*` matrix covers the model deltas: reset state, the
  holdover-rejection table, MSR bits, timebase reads/writes/privilege,
  the split-BAT SPR file and PM stubs, the word-alignment classes, the
  TEA machine-check image, and the optional-FP group (with the 601-side
  rejections).
- `tests/unit/suites/ppc_mmu/` — the MMU proof list: 601 BAT
  protection keys, T=1 with DT off and the SR-toggle alias, primary and
  secondary HTAB search with R/C write-back (PTEG addresses computed
  independently from Figure 6-19), exact DSI/ISI images, the abandoned
  update-form rule, the (PR,DT) SoA discipline, tlbie congruence classes,
  mtsr change-triggered invalidation, dcbz W/I, and the $00A00 contract.
  The `test_604_*` section proves the split I/D BAT files (and the
  architected format's BL/Vs/Vp/PP fields), BAT-before-segment ordering,
  real-mode segment blindness, the direct-store DSI/ISI images, the
  hardware-split page-crossing access over discontiguous translations,
  per-class tlbie, and the 604 dcbz rules.
- `tests/integration/pdm-rom-ladder/` — the shipping ROM as test program;
  high-water rung **L20** (the gray desktop through the Ariel scanout, with
  the AWACS chime, the exact VIA tick rate and the 68k emulator dispatching
  real 68k ROM code all asserted below it).
- `tests/unit/suites/ppc_disasm/` — vectors cross-validated against
  `powerpc-linux-gnu-objdump -b binary -m powerpc:601 -EB` (the RE
  workflow's oracle) over a directed sweep, a 10k-word fuzz corpus, and
  128 KB of the shipping PDM ROM's HWInit/nanokernel region, modulo
  objdump's simplified-mnemonic aliases and its POWER fallback spellings
  for invalid forms.  objdump accepts some 603+ instructions (`fsel`,
  `tlbld`) under `-m powerpc:601`; this decoder correctly rejects them.

## 7. Known debts

- **IABR and DABR are stored only**: no instruction or data breakpoint is
  taken.
- **`g_ppc_fetch` is a process-global alias** of the running core's fetch
  window (§2.1), kept because working on the window behind the core
  pointer cost the predecoded loop 2.7–3.9 % on the 604 and 750 bench
  rows.

## 8. See also

- [cores.md](cores.md): the main-CPU seam and the core contract.
- [predecode.md](predecode.md): the predecoded executor.
- [ppc_jit.md](ppc/ppc_jit.md): the translation tier.
- [memory.md](../memory/memory.md): the SoA arrays the core switches.
