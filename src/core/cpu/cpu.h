// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// cpu.h
// Public interface for the Motorola 68000/68020/68030/68040 CPU emulation.

#ifndef CPU_H
#define CPU_H

// === Includes ===
#include "checkpoint.h"
#include "common.h"
#include "debug.h" // cpu_debug_if_t (the main-CPU debug seam)

#include <stdbool.h>
#include <stdint.h>

// === Constants ===

// CPU model identifiers (the sole definition; decoders reach it via cpu_internal.h)
#define CPU_MODEL_68000 68000
#define CPU_MODEL_68020 68020
#define CPU_MODEL_68030 68030
#define CPU_MODEL_68040 68040

// True if the given CPU model carries (or is paired with) a floating-point
// unit in the machines we emulate: the 68000 compacts have none; the 68020
// and 68030 Macs pair with an external 68881/68882 on the coprocessor
// interface (a board without one sets the profile's fpu_absent), and the
// 68040 and the PowerPC models integrate one on-chip.  This is the single
// source of truth the machine capability probe derives `fpu` from, for 68K
// and PowerPC machines alike.  Implemented in cpu.c as an explicit model
// switch (not a `>=` compare); cpu_init_fpu allocates the 68881-format FPU
// state for the 68K models only, so a PowerPC model never gets one.
bool cpu_has_fpu(int cpu_model);

// Condition Code Register (CCR) bit masks
typedef enum {
    CPU_CCR_CARRY = 1 << 0,
    CPU_CCR_OVERFLOW = 1 << 1,
    CPU_CCR_ZERO = 1 << 2,
    CPU_CCR_NEGATIVE = 1 << 3,
    CPU_CCR_EXTEND = 1 << 4,
    CPU_CCR_MASK = (1 << 5) - 1,
} cpu_ccr_bit_t;

// Status Register (SR) bit masks (includes CCR bits)
typedef enum {
    CPU_SR_CARRY = CPU_CCR_CARRY,
    CPU_SR_OVERFLOW = CPU_CCR_OVERFLOW,
    CPU_SR_ZERO = CPU_CCR_ZERO,
    CPU_SR_NEGATIVE = CPU_CCR_NEGATIVE,
    CPU_SR_EXTEND = CPU_CCR_EXTEND,

    CPU_SR_IPL0 = 1 << 8,
    CPU_SR_IPL1 = 1 << 9,
    CPU_SR_IPL2 = 1 << 10,
    CPU_SR_INTERRUPT_MASK = CPU_SR_IPL0 | CPU_SR_IPL1 | CPU_SR_IPL2,

    CPU_SR_RESERVED11 = 1 << 11,
    CPU_SR_MASTER = 1 << 12, // M: unused on 68000, present on later models
    CPU_SR_SUPERVISOR = 1 << 13,
    CPU_SR_TRACE0 = 1 << 14, // T0: unused on 68000 (68020+ only)
    CPU_SR_TRACE1 = 1 << 15,
} cpu_sr_bit_t;

// === Type Definitions ===
struct cpu;
typedef struct cpu cpu_t;

// === Lifecycle (Constructor / Destructor / Checkpoint) ===

// Create a CPU of the given CPU_MODEL_* and bind its `machine.cpu` object node.
cpu_t *cpu_init(int cpu_model);

struct object; // `node`: the one the build engine made, or NULL (object_claim)
// cpu_init with the FPU's presence stated: `fpu` false builds the model
// without its floating-point unit (the 68LC040), so every FPU instruction
// takes the F-line trap and the OS falls back to software floating point.
cpu_t *cpu_init_fpu(struct object *node, int cpu_model, bool fpu);

// The main CPU as the build engine makes it (machine_build.h): the class of
// a CPU of `model`, with the model, whether its FPU is fitted and whether
// its MMU is: a 68030's and a 68040's are on the chip; a 68020's is an
// MC68851 in its coprocessor socket (`mmu851`), or none.  The CPU makes its
// MMU, machine.cpu.mmu, and hangs it on the memory map.  Its construct sets
// cfg->cpu.
typedef struct cpu_params {
    int model;
    bool fpu;
    bool mmu851;
} cpu_params_t;
struct class_desc;
const struct class_desc *cpu_class_for(int model);

// Load a saved CPU over one as built (cpu_checkpoint's block).
void cpu_load(cpu_t *cpu, checkpoint_t *checkpoint);

// The CPU half of a reset: everything inside the package, PC and SSP reloaded
// from the vectors at $0/$4.  The BUS half must already have run -- those
// vectors are ROM only while the overlay is armed.  Level 2 (machine.reset(),
// the reset button, Cuda CMD_RESET) is the board's /RESET net plus one of these.
// cpu_reset_to_vector_68030 also serves the 68000 and the 68020 (with its
// MC68851, when one is fitted).
void cpu_reset_to_vector_68030(cpu_t *restrict cpu);
void cpu_reset_to_vector_68040(cpu_t *restrict cpu);

// Free a CPU created by cpu_init, with its object nodes and owned FPU/040 MMU.
void cpu_delete(cpu_t *cpu);

// Save CPU state (register file, 040 MMU, FPU) to a checkpoint.
void cpu_checkpoint(cpu_t *restrict cpu, checkpoint_t *checkpoint);

// Attach an MMU instance to a CPU made outside the build engine (a unit
// test's).  Sets `cpu->mmu` and creates a `cpu.mmu` child object so debug
// probes can read TC/CRP/SRP/TT0/TT1.  Idempotent.  A machine's CPU makes
// its own (cpu_params_t).
void cpu_attach_mmu(cpu_t *cpu, void *mmu);

// The CPU's paged MMU as the memory map uses it (g_mmu): the 68030's PMMU or
// the 68020's MC68851, or the 68040's MMU; NULL where there is none.
struct mmu_state *cpu_mmu(cpu_t *cpu);

// === Operations ===

// Run the model's decoder until the burn-down counter *instructions reaches 0.
void cpu_run_sprint(cpu_t *restrict cpu, uint32_t *instructions);

// The buffer cpu_disasm writes into: an exhaustive sweep puts the longest
// line at 76 bytes (see debug.h's disasm seam)
#define CPU_DISASM_BUF_SIZE 100

// Disassemble the instruction in instr[] into buf, at most `cap` bytes
// including the NUL (a longer line is truncated); returns its length in words.
int cpu_disasm_n(uint16_t *instr, char *buf, size_t cap);

// cpu_disasm_n into a buffer of CPU_DISASM_BUF_SIZE bytes.
int cpu_disasm(uint16_t *instr, char *buf);

uint32_t cpu_get_an(cpu_t *restrict cpu, int n);

uint32_t cpu_get_dn(cpu_t *restrict cpu, int n);

uint32_t cpu_get_pc(cpu_t *restrict cpu);

uint32_t cpu_get_ssp(cpu_t *restrict cpu);

uint32_t cpu_get_msp(cpu_t *restrict cpu);

uint32_t cpu_get_usp(cpu_t *restrict cpu);

uint16_t cpu_get_sr(cpu_t *restrict cpu);

bool cpu_is_supervisor(cpu_t *restrict cpu);

void cpu_set_an(cpu_t *restrict cpu, int n, uint32_t value);

void cpu_set_dn(cpu_t *restrict cpu, int n, uint32_t value);

void cpu_set_pc(cpu_t *restrict cpu, uint32_t value);

void cpu_set_ssp(cpu_t *restrict cpu, uint32_t value);

void cpu_set_msp(cpu_t *restrict cpu, uint32_t value);

void cpu_set_usp(cpu_t *restrict cpu, uint32_t value);

void cpu_set_sr(cpu_t *restrict cpu, uint16_t sr);

// Get/set interrupt priority level
uint32_t cpu_get_ipl(cpu_t *restrict cpu);

void cpu_set_ipl(cpu_t *restrict cpu, uint32_t value);

// STOP-halt support: query the halt state and let the scheduler service an
// interrupt that should wake a halted CPU (see cpu.c).
bool cpu_is_stopped(cpu_t *restrict cpu);
void cpu_poll_interrupt(cpu_t *restrict cpu);

// Hold the CPU as a machine whose power has gone: stopped, with every
// maskable interrupt masked, so it executes nothing more while the scheduler
// keeps time.  Only a reset (a power cycle) brings it back.
void cpu_power_off(cpu_t *restrict cpu);

// Point the memory system's active view (the supervisor or user tables) at
// the CPU's own privilege.  The CPU re-derives it when it runs; a debugger
// read before that -- right after a checkpoint load, which selects the
// supervisor view -- needs it now.
void cpu_select_active_view(cpu_t *restrict cpu);

// Get/set vector base register (68010+)
uint32_t cpu_get_vbr(cpu_t *restrict cpu);

void cpu_set_vbr(cpu_t *restrict cpu, uint32_t value);

// 68K adapter for the main-CPU debug seam: PC access, pc-based disassembly
// through the memory system, and logical→physical translation.  system_create
// stores the result in config_t.cpu_dbg.
cpu_debug_if_t cpu_debug_if(cpu_t *cpu);

// The CPU's node in the machine's tree (its checkpoint block is keyed by
// the node's path, checkpoint_blocks.h).
struct object *cpu_object(cpu_t *self);

// === The 68K register snapshot at a latched MMU fault ===
//
// The memory slow path that latches a deferred bus error (memory.h) copies
// the running CPU's register file here; the CPU's bus-error retry restores
// what the instruction changed after the fault from it.
// The 68K register file (d[8] then a[8]) of the PMMU CPU running the current
// sprint (set by cpu_run_sprint, NULL for the 68000), and a copy of it taken
// when the instruction's first MMU fault is latched.  exception_bus_error_retry
// restores from the copy what the op body changed after the fault (see there).
extern uint32_t *g_bus_fault_regfile;
extern uint32_t g_bus_fault_regs[16];
extern bool g_bus_fault_regs_valid;
extern unsigned g_bus_fault_size; // bytes of the access that faulted (with the copy)

#endif // CPU_H
