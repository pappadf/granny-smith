// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// debug.h
// Public interface for debugging, breakpoints, and tracing.

#ifndef DEBUG_H
#define DEBUG_H

// === Includes ===
#include "addr_format.h"
#include "common.h"
#include "debug_cpu.h"
#include "gs_assert.h"
#include "object.h"
#include "value.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// === Forward Declarations ===
struct cpu;
struct object;
struct value_map_builder;

// === Main-CPU debug interface ===
// The handful of debugger paths that reach into the main CPU (PC reads for
// breakpoints/trace, disassembly, logical→physical translation) go through
// this vtable so they work unchanged whichever architecture owns the machine.
// Populated by system_create from the active core's adapter (the 68K one is
// cpu_debug_if() in cpu.c); fetched via system_cpu_debug_if().
typedef struct cpu_debug_if {
    void *ctx; // the core instance (cpu_t / ppc_t / dsp3210_t)
    uint32_t (*get_pc)(void *ctx);
    void (*set_pc)(void *ctx, uint32_t pc); // NULL on a core the debugger cannot redirect
    // Disassemble one instruction at pc using the core's own memory view into
    // buf (mnemonic + '\t' + operands, or the whole text with no tab for an
    // algebraic syntax like the DSP3210's; empty string for illegal
    // encodings; buf holds `buflen` >= 100 bytes).  Returns bytes consumed
    // (68K: 2..20; PPC and DSP3210: always 4).
    // Every backend writes bounded by `buflen` (the 68K one through
    // cpu_disasm_n).  An exhaustive sweep (every MOVEM mask x every
    // full-format extension word x six MOVEM opcodes, plus an all-opcode
    // pass) puts the 68K worst case at 76 bytes against the caller's 100, so
    // a line is never truncated in practice.
    int (*disasm)(void *ctx, uint32_t pc, char *buf, size_t buflen);
    // Translate a logical address in the core's current context; *ok reports
    // whether a valid translation exists (identity when translation is off).
    uint32_t (*translate)(void *ctx, uint32_t logical, bool *ok);
    // Translate a logical address in the MAC WORLD's context — the space the
    // 68k Toolbox's low-memory globals live in — independent of where the
    // sprint stopped.  NULL means the mac world is the core's own space
    // (every 68K machine); the PPC core supplies the user-data view here,
    // because on PDM the nanokernel relocates logical page 0 away from
    // physical 0 once the framebuffer claims it.
    uint32_t (*translate_mac)(void *ctx, uint32_t logical, bool *ok);
    // --- for debug.frame, so it needs no architecture-specific code ---
    // Short architecture tag: "m68k", "ppc" or "dsp3210".
    const char *arch;
    // Put the core's register file into `regs` (name -> integer).
    void (*regs)(void *ctx, struct value_map_builder *regs);
    // Put the FPU register file into `fpu` and return true; return false,
    // writing nothing, when the core has no FPU.
    bool (*fpu)(void *ctx, struct value_map_builder *fpu);
    // Instruction-side logical→physical, for disassembly rows.  NULL means
    // the same as `translate` (68K); PPC's instruction and data BATs differ.
    // Both NULL: the core addresses physical memory directly (the DSP3210).
    uint32_t (*translate_code)(void *ctx, uint32_t logical, bool *ok);
    // True in supervisor state: which MMU context a debugger read uses.
    bool (*is_supervisor)(void *ctx);
} cpu_debug_if_t;

// The frame contract every CPU-like object shares: `debug.frame`,
// `machine.cpu.frame` and an auxiliary core's `frame` (machine.dsp) take
// these arguments -- (addr, count, before), all optional -- and answer
// debug_frame_build's map, {arch, pc, regs, rows, fpu?}, built from the
// core's cpu_debug_if_t.  debug.c documents the shape.
#define DEBUG_FRAME_NARGS 3
extern const arg_decl_t debug_frame_args[DEBUG_FRAME_NARGS];
value_t debug_frame_build(const cpu_debug_if_t *dif, const char *who, int argc, const value_t *argv);

// The values of every `space` argument: "logical", "physical".
extern const char *const debug_space_values[];

// The `debug.find` class (memory search, cmd_find.c).
extern const class_desc_t find_class;

// Read the optional `space` argument at argv[idx] (VK_ENUM over
// debug_space_values, or its string): "logical" (the default, also when
// omitted) or "physical".  Returns false for anything else.
bool debug_parse_space(int argc, const value_t *argv, int idx, bool *physical);

// The Lisa's memory views for the inspection methods that take an optional
// `context` (memory.dump, memory.peek.bytes, debug.disasm): read the
// argument at argv[idx] (0-3; omitted: the CPU's current view) and, on a
// Lisa, point the side-effect-free reads at that context -- or at physical
// main memory when `physical` -- until debug_view_end(*prev).  A context on
// a machine without contexts fails with *err set.  Every other machine
// keeps its reads as they were.
bool debug_view_begin(int argc, const value_t *argv, int idx, bool physical, int *prev, value_t *err);
void debug_view_end(int prev);

// Resolve a 68k low-memory address through the mac-world translation
// (identity on 68K machines and when no machine is live).  Shared by
// debug.mac and the globals object methods.
uint32_t debug_mac_xlate(uint32_t addr);

// True while the guest runs the Macintosh Operating System itself, not just
// on a Macintosh: ROMBase points at the machine's ROM and, on a 68K, the
// A-trap vector at Mac OS's dispatcher (on a Lisa: MacWorks).
// debug.mac.mode "on"/"off" forces the answer.  debug.mac.os; the Mac OS part
// of the machine watch's status line (watch.c) applies only then.
bool debug_mac_os_running(void);

// The guest's cursor (MTemp, h then v) while Mac OS runs: false, leaving
// *x and *y alone, when it does not (debug_mac_os_running).
bool debug_mac_cursor(int *x, int *y);

struct breakpoint;
typedef struct breakpoint breakpoint_t;

struct logpoint;
typedef struct logpoint logpoint_t;

// Logpoint kind.  PC logpoints fire when the CPU executes at an address range
// (cheap; checked in the debug step hook).  Memory logpoints fire on reads or
// writes to a physical/logical address range (forces the page through the
// memory slow path).
enum logpoint_kind {
    LP_KIND_PC = 0, // fire on PC match
    LP_KIND_WRITE = 1, // fire on memory write
    LP_KIND_READ = 2, // fire on memory read
    LP_KIND_RW = 3, // fire on read or write
};

// === Type Definitions ===

// Debugger state.  Opaque: the definition (breakpoint/logpoint lists, trace
// rings, sparse-id counters, object-tree nodes) is private to debug.c, and
// every consumer goes through the functions below.
struct debug;
typedef struct debug debug_t;

// === Lifecycle (Constructor / Destructor) ===

debug_t *debug_init(void);

// Called after every GS_ASSERT failure and every GS_UNIMPLEMENTED report, once
// the diagnostics are printed and the machine is stopped.  `kind` is
// "assertion" or "unimplemented function"; `expr` is the failed condition,
// or NULL.  One hook per process, set by the platform at startup -- not per
// machine, so a failure while a machine is being built (a checkpoint restore)
// reaches it too.  NULL for none.
typedef void (*debug_failure_hook_fn)(const char *kind, const char *expr, const char *file, int line, const char *func);
void debug_set_failure_hook(debug_failure_hook_fn fn);
void debug_cleanup(debug_t *debug);

// machine.screen, the display the user sees: per machine, made by
// system_create once the machine is built and deleted with it.  Its methods
// read the machine's selected display; its `source` names it.
struct config;
typedef struct screen screen_t;
screen_t *screen_init(struct config *cfg);
void screen_delete(screen_t *sc);

// Counts a completed frame-unit and emits the screen's `frame` event
// (scheduler_run_frame calls it, beside its frame hook)
void screen_frame_done(void);

// === Operations ===

// Framebuffer utilities — used by the typed `screen.*` methods.  Each takes a const display_t * so the
// helper can read `bits`, `width`, `height`, `stride`, `format`, and, for
// the indexed formats, `clut`.
struct display;
typedef struct display display_t;
uint32_t framebuffer_checksum(const display_t *d);
uint32_t framebuffer_region_checksum(const display_t *d, int top, int left, int bottom, int right);
// Compare the framebuffer against a reference PNG.  `exclude_rect`, when
// non-NULL, points to {top, left, bottom, right} (half-open) — pixels inside
// that region are masked out of the comparison in both images (used to ignore
// blinking carets and other incidental, phase-dependent pixels).  Pass NULL to
// compare the whole screen.
int match_framebuffer_with_png(const display_t *d, const char *filename, const int *exclude_rects, int n_rects);
int save_framebuffer_as_png(const display_t *d, const char *filename);
// Decode a width x height PNG into a caller-owned RGBA8888 buffer
// (width*height*4 bytes).  Returns 0 / -1 (the machine.videoin.load path).
int debug_load_png_rgba(const char *filename, int width, int height, uint8_t *out_rgba);

void debugger_disasm_pc(char *buf, size_t buf_size);

// Disassemble one instruction at addr into buf (address-prefixed line).
// Returns the instruction length in BYTES (advance addr by the return value).
int debugger_disasm(char *buf, size_t buf_size, uint32_t addr);

int debug_break_and_trace(void);

void debug_print_target_trace(void);

void debug_trace_capture_log(const char *line);

int debug_trace_is_active(void);

// Note the PC the next instruction starts at (run entry, interrupt entry),
// for the breakpoint resume skip (see debug.c).
void debug_note_pc(void);

// The operator wrote the PC (object setter, debugger redirect): drops a
// breakpoint resume skip armed for another address (see debug.c).
void debug_pc_written(uint32_t pc);

// True when the scheduler must single-step and probe after every
// instruction (an enabled breakpoint, a PC logpoint, ...; see debug.c).
// Disabled entries, and on 68K memory logpoints and watchpoints, need no
// probe: those run in full-length sprints.
bool debug_active(debug_t *debug);

// After a sprint run without probes: true, once, when a watchpoint fired in
// it (the hook already ended the sprint after the accessing instruction).
bool debug_take_watch_hit(debug_t *debug);

// Check if prompt/status line is enabled (IMP-308)
bool debug_prompt_enabled(void);

// Set the default for prompt (used by --no-prompt CLI flag so that every
// subsequent shell connection inherits the setting without having to send
// "prompt off" first).
void debug_set_prompt_default(bool enabled);

// === Exception trace ring ===
// Records every CPU bus error / exception as a ring buffer entry.  The
// 68K exception paths in cpu_internal.h call exc_trace_record(), the PPC
// exception entry in ppc.c exc_trace_record_ppc().  Enable
// streaming with `log.set class=m68030 level=3` (the CPU class's `exception` event), dump the ring with
// `debug.exceptions`.

// Which architecture recorded a ring entry.  One shared ring for all main-CPU
// architectures — the fields below are reused by role per arch: on PPC,
// `vbr` carries MSR, `format_frame` carries the vector
// offset, and `fault_addr` carries DAR.  The dump prints per-arch.
enum exc_trace_arch {
    EXC_ARCH_M68K = 0,
    EXC_ARCH_PPC = 1,
};

typedef struct exc_trace_entry {
    uint64_t ts; // CPU instruction count at the exception
    uint32_t faulting_pc; // cpu->instruction_pc when the fault occurred
    uint32_t saved_pc; // PC stacked (differs from faulting_pc on retry vs skip)
    uint32_t fault_addr; // faulting address written to stack frame (PPC: DAR)
    uint32_t vbr; // 68K vector base (PPC: MSR)
    uint32_t vector; // exception vector (0x008 = bus error, etc.)
    uint16_t sr;
    uint16_t format_frame; // 68K: 0xA/0xB/0x0/0x2 (PPC: vector offset)
    uint8_t rw; // 1=read, 0=write
    uint8_t double_fault_kind; // 0 = none, 1 = retry double-fault detected
    uint8_t arch; // enum exc_trace_arch — selects the dump format
} exc_trace_entry_t;

// Record one exception event (called from cpu_internal.h exception paths)
void exc_trace_record(uint32_t vector, uint32_t faulting_pc, uint32_t saved_pc, uint32_t fault_addr, uint32_t rw,
                      uint32_t vbr, uint16_t sr, uint16_t format_frame, int double_fault_kind);

// Record one PowerPC exception (called from ppc.c's exception entry)
void exc_trace_record_ppc(uint32_t vector, uint32_t resume_pc, uint32_t dar, uint32_t msr);

// The CPU's `irq` event (a state): a 68K's interrupt level changed (cpu.c),
// a PowerPC's external interrupt line (ppc.c, with its CPU object)
void debug_irq_level(uint32_t level);
void debug_irq_level_ppc(struct object *cpu, uint32_t level);

#endif // DEBUG_H
