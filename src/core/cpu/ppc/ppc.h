// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// ppc.h
// Public interface for the PowerPC main-CPU core (MPC601 / MPC604 / MPC750).
//
// The module is named `ppc`, not `ppc601`: the decode tree and register file
// are architectural 32-bit PowerPC, with model-specific behavior carried
// behind cpu_model discrimination the way cpu.c discriminates 68000/030/040.
// Three models exist:
//   CPU_MODEL_PPC601 — POWER holdovers, MQ, RTC-instead-of-timebase, the
//     601 unified BAT format, the $00A00/$02000 vectors;
//   CPU_MODEL_PPC604 — timebase/mftb, architected split I/D BATs, per-class
//     tlbie + tlbsync, POW/BE/RI/PM MSR bits, the optional FP group
//     (fsel/fres/frsqrte/stfiwx), holdover rejection, trace at $00D00;
//   CPU_MODEL_PPC750 — the 604's programming model plus the 750's
//     implementation registers: L2CR with the global-invalidate handshake,
//     read-only HID1 (PLL_CFG), THRM1-3/ICTC, its own performance-monitor
//     map; no PIR, no SDA (MPC750UM Table 2-49).
//
// Unlike the auxiliary DSP3210 core, this is a MAIN CPU (cores.md): it reads
// and writes guest memory through the global fast-path accessors
// (memory.h g_active_read/write), owns the supervisor/user SoA switch on
// MSR[PR] transitions, and registers `machine.cpu` and the `$` register
// aliases when instantiated by a machine.
//
// Sources of truth: Motorola/IBM, "PowerPC 601 RISC Microprocessor User's
// Manual", 1995 (MPC601UM/AD) for the 601 model, and "PowerPC 604 RISC
// Microprocessor User's Manual", 1994 (MPC604UM/AD) plus "PowerPC
// Microprocessor Family: The Programming Environments" (MPCFPE32B) for the
// 604, and "MPC750 RISC Microprocessor User's Manual" (MPC750UM/D) for the
// 750 — chapter/table references in comments cite those documents.

#ifndef GS_CPU_PPC_H
#define GS_CPU_PPC_H

#include "checkpoint.h"
#include "common.h"
#include "debug.h" // cpu_debug_if_t
#include "memory.h" // memory_cpu_hooks_t
#include "scheduler.h" // sched_cpu_if_t

#include <stdbool.h>
#include <stdint.h>

struct ppc;
typedef struct ppc ppc_t;

// === Lifecycle ===

struct object; // `node`: the one the build engine made, or NULL (object_claim)
// Create a core of `cpu_model` (CPU_MODEL_PPC601 / 604 / 750) in the
// hard-reset state: 601 per 601UM Table 5-8 (MSR = $00001040 (ME + EP),
// PVR = $00010001, HID0 = $80010080); 604 per 604UM §8.8.4 (MSR = $00000040
// — HRESET sets only IP — PVR = $00040103, HID0 = 0); 750 per 750UM Table
// 2-19 (MSR = $00000040, PVR = $00080202, HID0 = L2CR = 0).
// Registers the `machine.cpu` object node and `$` register aliases (the
// main-CPU privilege per docs/internals/core/cpu/cores.md).
ppc_t *ppc_init(struct object *node, int cpu_model);

// The core as the build engine makes it (machine_build.h): a node of
// ppc_class_for(model), named "cpu", with these parameters.
// The core's parameters: its model; the board's straps -- with
// `set_identity`, the PVR (0: the model's default part) and the 750's HID1
// (PLL_CFG), applied as ppc_set_identity does -- and the timebase/decrementer
// tick (ppc_bind_time's `tick_hz`, bound by the board once its scheduler
// exists).
typedef struct ppc_params {
    int model;
    bool set_identity;
    uint32_t pvr, hid1;
    uint32_t tb_hz;
} ppc_params_t;
struct class_desc;
const struct class_desc *ppc_class_for(int model);
// Load a saved core over one as built (ppc_checkpoint's block).
void ppc_load(ppc_t *p, checkpoint_t *checkpoint);

// The hooks this CPU hangs on its machine's memory map
// (memory_map_set_cpu_hooks): logical fills in the user SoA arrays, the
// map-changed notification and the logical->physical translation.
memory_cpu_hooks_t ppc_memory_hooks(ppc_t *p);

void ppc_delete(ppc_t *p);

void ppc_checkpoint(ppc_t *restrict p, checkpoint_t *checkpoint);

// Profile-chosen identity: the PVR (0 = the model's default part) and, on
// the 750, the HID1 image — PLL_CFG[0-3] in bits 31-28, from which the ROM
// derives the published core clock.  Both survive hard resets (they are
// pins and mask ROM, not processor state).  Call right after ppc_init.
void ppc_set_identity(ppc_t *p, uint32_t pvr, uint32_t hid1);

// Hard reset (power-on): per-model register state (see ppc_init); the
// cpu_model itself survives.  Execution resumes at $FFF00100 (MSR[EP]=1
// vectors the reset exception high on both models).
void ppc_reset(ppc_t *p);

// === Execution ===

// Burn-down sprint execution (the main-CPU seam ABI, scheduler.h):
// executes until *instructions reaches 0.  A memory-layer fault zeroes the
// counter through g_bus_error_instr_ptr; the epilogue delivers it as a
// machine check (601UM §5.4.2 — the TEA path).
void ppc_run(ppc_t *restrict p, uint32_t *instructions);

// The same sprint for a debugged machine: slot for slot what ppc_run does --
// the same folds, interrupts and exceptions at the same instructions -- with
// the debugger's probe (debug_break_and_trace) before every instruction an
// instrument may fire at (debug_probe_site), folded branches and branch
// targets included.  `probed_pc` is the PC already
// probed, whose instruction runs without another probe.  The probe due when
// the sprint runs out is the scheduler's: the return value says whether.
sched_probe_t ppc_run_probed(ppc_t *restrict p, uint32_t *instructions, uint32_t probed_pc);

// Scheduler adapter (multi-cpu seam).  is_stopped is always false: the 601
// has no STOP-equivalent the Mac uses (guest idles in loops).
sched_cpu_if_t ppc_sched_if(ppc_t *p);

// Bind the RTC/TB/DEC time source: the time SPRs are derived from
// scheduler_cpu_cycles via the reduced rational tick_hz/freq_hz.  On the 601
// `tick_hz` is the 7.8336 MHz RTC input (RTCL advances 128 ns-units, DEC
// decrements 128 units per tick); on the 604 it is the timebase rate (bus
// clock / 4 — 604UM §1.3.2.2), with TB incrementing and DEC decrementing once
// per tick.  Registers the "ppc.dec" event type, so call it at construction.
// Unbound (unit tests), the time SPRs are static state.
void ppc_bind_time(ppc_t *p, struct scheduler *s, uint32_t freq_hz, uint32_t tick_hz);

// Debugger adapter: PC access, pc-based disassembly, logical→physical
// translation.
cpu_debug_if_t ppc_debug_if(ppc_t *p);

// === External interrupt line ===

// Level of the external-interrupt input (PDM: AMIC's CpuInt*).  Level-
// sensitive: while high and MSR[EE]=1 the core takes the $00500 exception,
// including immediately after rfi/mtmsr re-enable (the family recomputes and
// re-asserts after every flag/enable write).
void ppc_set_ext_irq(ppc_t *p, bool level);
// The external-interrupt input's level, as the CPU last latched it (saved).
bool ppc_ext_irq(const ppc_t *p);

// Re-evaluate pending interrupts now (the sched-if poll hook): takes the
// external or decrementer exception if one is pending and MSR[EE] allows.
void ppc_poll_interrupt(ppc_t *p);

// === MMU ===

// Drop every cached translation (user-SoA fills, translation TLB, fetch
// window).  The family calls this when the PHYSICAL map changes under
// the MMU's feet — the HMC bank remap — mirroring what mtsr/BAT/SDR1
// writes do from guest code.
void ppc_mmu_invalidate_all(ppc_t *p);

// === Register access (tests / glue; the shell reads via machine.cpu.*) ===

uint32_t ppc_get_pc(ppc_t *restrict p);
uint32_t ppc_get_gpr(ppc_t *restrict p, int n);
// The link register (a logpoint's call span reads the return address there)
uint32_t ppc_get_lr(ppc_t *restrict p);
void ppc_set_msr(ppc_t *restrict p, uint32_t value);

// === Data-cache lines held over device pages ===
// The CPUs here have no data cache: RAM is always current, and a device sees
// each store as it is made.  The exception is a line the cache allocates
// without reading it -- a PowerPC dcbz on a cacheable (W=0, I=0) mapping of a
// device.  The hardware then holds the zeroed line in the cache, the guest's
// stores fill it there, and the device sees the whole line at a dcbst or
// dcbf, or when it is evicted.  ATI's Rage Pro driver streams host data this
// way: one dcbz of a HOST_DATA line, then stmw and dcbst for every line of
// the transfer (a dcbst leaves the line valid), so the card takes each as a
// 32-byte burst.  Written straight through, the zeros would reach the card
// as data.
//
// The CPU owns a small fully-associative set of such lines (its storage, so
// a checkpoint carries it); g_mem_lines points at it while any is held.
// Device accesses that fall in a held line are served from it, and a store
// makes it dirty; a dirty line reaches its device as one write_line.  The
// cache holds 1024 lines; MEM_LINES is what any fill pattern holds over
// devices at once, and past it the least recently used line is evicted.
#define MEM_LINES 8u
typedef struct mem_line {
    uint32_t phys; // line-aligned physical address
    uint32_t ea; // the effective address the CPU allocated it at (dcbst/dcbf/dcbi match it)
    uint32_t held;
    uint32_t dirty; // stored to since it last went out
    uint32_t aged; // a sprint ended with the line idle (memory_lines_age)
    uint32_t used; // the set's clock at its last use (LRU)
    uint8_t bytes[MEM_LINE_SIZE]; // the line's contents, in address order
} mem_line_t;
typedef struct mem_lines {
    uint32_t count; // lines held
    uint32_t clock;
    mem_line_t line[MEM_LINES];
} mem_lines_t;
extern mem_lines_t *g_mem_lines;
// dcbz: hold the zeroed (dirty) line at `phys`, allocated at `ea`, in `set`.
void memory_line_hold(mem_lines_t *set, uint32_t phys, uint32_t ea);
// dcbst: write the line held at `ea` to its device if dirty; it stays held.
void memory_line_clean(uint32_t ea);
// dcbf: write it if dirty and release it.
void memory_line_flush(uint32_t ea);
// dcbi: release it without writing.
void memory_line_drop(uint32_t ea);
// Release every line, writing none (a reset).
void memory_lines_drop_all(mem_lines_t *set);
// A sprint ended: a line left idle through two sprint ends is flushed,
// standing in for the eviction that eventually writes back a line the guest
// never flushes.  A store into the line or a dcbst of it counts as use.
void memory_lines_age(void);

#endif // GS_CPU_PPC_H
