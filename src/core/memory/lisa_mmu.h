// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// lisa_mmu.h
// Apple Lisa custom segment MMU (NOT a Motorola PMMU).
//
// A 1K x 12-bit descriptor RAM mapping 128 logical segments x 4 contexts onto
// three disjoint physical spaces (main RAM / I/O / special-I/O), with 512-byte
// pages and a power-on START (setup) mode that bypasses translation.  See
// docs/reference/machines/lisa/lisa.md §4-5 for the model.
//
// Integration seam: the Lisa machine routes ALL CPU memory accesses through
// this module via the slow path in memory.c (gated on g_lisa_mmu != NULL).
// The Lisa fast-path SoA cache is intentionally left empty in this first cut,
// so every access takes the slow path and is fully translated here; SoA
// fast-path filling is a later performance optimisation.

#ifndef LISA_MMU_H
#define LISA_MMU_H

#include "line.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "checkpoint.h"
#include "common.h"
#include "mmu_trace.h"

struct memory_interface;
typedef struct memory_interface memory_interface_t;

typedef struct lisa_mmu lisa_mmu_t;

// Global active Lisa MMU.  Non-NULL only while a Lisa/XL machine is active;
// memory.c's slow path delegates to lisa_mmu_* when this is set.  NULL for
// every Mac-architecture machine (which use g_mmu / the direct page table).
extern lisa_mmu_t *g_lisa_mmu;

// === Lifecycle =============================================================

// Create the segment MMU over the machine's physical RAM and 16 KB boot ROM.
// Installs itself as g_lisa_mmu.  Power-on state: START set, descriptors
// cleared (so contexts 1-3 read back as "unprogrammed").
// ram_high: true for the Lisa 2 / Office-System layout (DRAM based at $80000,
// the way Lisa memory boards actually populate the space — required for LOS to
// lay out its real-memory segments and kernel stack); false for the Macintosh
// XL, whose MacWorks framebuffer and boot path live in low RAM (based at 0).
lisa_mmu_t *lisa_mmu_init(uint8_t *ram, uint32_t ram_size, uint8_t *rom, uint32_t rom_size, bool ram_high);

// Tear down and clear g_lisa_mmu.
void lisa_mmu_delete(lisa_mmu_t *m);

// Power-on state: START set, descriptor RAM and every latch as a freshly
// constructed MMU has them.  A power cycle, not a reset: reset clears neither
// the latches nor the SRAM.
void lisa_mmu_power_on(lisa_mmu_t *m);

// Read the live LisaOS on-screen cursor X/Y (OS globals $CC00F0 / $CC00F2, read
// in supervisor context) for the COPS absolute-positioning "warp" closed loop.
// Returns false if the globals block is not currently mapped.  `ctx` is accepted
// for API compatibility but ignored (the cursor lives in supervisor space).
bool lisa_mmu_get_cursor(int ctx, int *x, int *y);

// True while the machine runs MacWorks (the Macintosh system on Lisa
// hardware): ROMBase and the line-A vector, read in context 0, point at the
// Macintosh ROM image MacWorks loaded.  The cursor warp and the debugger's
// Macintosh views follow it.
bool lisa_mmu_runs_macworks(void);

// Side-effect-free translation of a logical address, for debuggers: the
// physical address and, in *space (may be NULL), which physical space it is
// in -- "ram", "io", "rom" or "mmureg" (descriptor RAM in START mode).
// False for an invalid, unprogrammed or out-of-limit segment.  Supervisor
// mode uses context 0, as the hardware does.
bool lisa_mmu_translate(lisa_mmu_t *m, uint32_t addr, bool supervisor, uint32_t *phys, const char **space);

// The debugger's translation for machine.cpu.mmu.translate / walk / map
// (mmu_trace.h): the answer with its physical space and the access the
// segment allows, and, given a trace, the segment descriptor consulted.
// START-mode bypass resolves as "identity" with no steps.  `ctx` 0-3 reads
// that context's descriptors whatever `supervisor` says (LISA_CTX_CPU: the
// hardware's choice -- 0 in supervisor mode, else the latch context).
#define LISA_CTX_CPU (-1)
void lisa_mmu_debug_translate(lisa_mmu_t *m, uint32_t addr, bool supervisor, int ctx, mmu_xlate_t *x,
                              mmu_trace_t *trace);

// The MMU as the build engine makes it (machine_build.h): the board's `mmu`
// (machine.board.mmu), over the machine's memory map, a part of the
// checkpoint by its path.  Its translate/walk/map/peek answer as every other
// MMU kind's do.
typedef struct lisa_mmu_params {
    bool ram_high; // lisa_mmu_init's ram_high: the Lisa 2's layout, not the Macintosh XL's
} lisa_mmu_params_t;
struct class_desc;
extern const struct class_desc lisa_mmu_class;

// Save / restore descriptor RAM + latches (checkpoint parity).
void lisa_mmu_checkpoint(lisa_mmu_t *m, checkpoint_t *cp);
void lisa_mmu_checkpoint_restore(lisa_mmu_t *m, checkpoint_t *cp);

// === I/O-space device registration =========================================
//
// Lisa peripherals live at PHYSICAL I/O addresses ($00C000-$00FFFF); the MMU's
// I/O space tag routes a translated access here.  Machine code registers each
// device's physical range so later steps (VIA, SCC, floppy, Widget) can hook
// in.  `base`/`size` are physical I/O addresses; reads/writes are dispatched
// with the offset already subtracted (addr - base), matching memory_interface.
void lisa_mmu_map_io(lisa_mmu_t *m, uint32_t phys_base, uint32_t size, const memory_interface_t *iface, void *dev);

// Current video framebuffer physical base, derived from the Video Address
// Latch ($00E800): the latch holds A15-A20, i.e. base = latch << 15, masked
// into installed RAM.  The machine reads this each frame to locate the
// framebuffer (docs/reference/machines/lisa/lisa.md §8 / §6.2).
uint32_t lisa_mmu_video_base(const lisa_mmu_t *m);

// True when the vertical-retrace (VBL) interrupt is enabled (VTMSK latch).
bool lisa_mmu_vbl_enabled(const lisa_mmu_t *m);

// The level-7 parity NMI (a line, driven on every assertion).  The MMU asserts
// it when a read hits a location written with deliberately-bad parity (the
// ROM's PARTST), and clears it on PAROFF.  The machine routes it to the CPU
// IPL.
line_t *lisa_mmu_nmi(lisa_mmu_t *m);

// Pulse the Status Register vertical-retrace bit (bit 2) for one frame so the
// ROM's video test / the OS VBL handler observe a retrace.  Called by the
// machine's frame tick (lisa_vbl).  Returns the prior bit state.
void lisa_mmu_set_vbl_active(lisa_mmu_t *m, bool active);
// True while a VBL interrupt is latched (set by the frame tick, cleared on ack).
bool lisa_mmu_vbl_active(const lisa_mmu_t *m);
// Fired when the OS's read of the Status Register acks the latched VBL.
pulse_t *lisa_mmu_vbl_ack(lisa_mmu_t *m);

// Provide the cycle counter the Status Register's vertical-retrace bit is
// derived from.  The video state machine scans continuously, so bit 2 is a pure
// function of the cycle position within the ~60 Hz frame (high during the
// retrace window, low during active scan) — modelled from this clock.
struct scheduler;
void lisa_mmu_set_clock(lisa_mmu_t *m, struct scheduler *sched);

// === CPU slow-path delegates (called from memory.c) =========================
//
// `supervisor` selects the MMU context: supervisor mode forces context 0;
// user mode uses the SEG1/SEG2 latch context.  These perform the full segment
// translation, space routing, and limit/permission checks, raising a 68000
// bus error (via the g_bus_error_* globals) on a violation.
uint8_t lisa_mmu_read8(uint32_t addr, bool supervisor);
uint16_t lisa_mmu_read16(uint32_t addr, bool supervisor);
uint32_t lisa_mmu_read32(uint32_t addr, bool supervisor);
void lisa_mmu_write8(uint32_t addr, bool supervisor, uint8_t value);
void lisa_mmu_write16(uint32_t addr, bool supervisor, uint16_t value);
void lisa_mmu_write32(uint32_t addr, bool supervisor, uint32_t value);

// Side-effect-free read for debug/inspection (memory.peek/.dump): translate and
// read RAM/ROM, return all-ones for unmapped/invalid, never fault or strobe.
// It reads through the debug view (lisa_mmu_debug_view_set) when one is set.
uint32_t lisa_mmu_debug_read(uint32_t addr, unsigned size, bool supervisor);

// Side-effect-free read of main memory by PHYSICAL address (the 21-bit RAM
// address a RAM segment's SOR selects; the I/O and ROM spaces are reached
// through their segments only).  *ok is false beyond installed RAM.
uint32_t lisa_mmu_debug_read_phys(uint32_t phys, unsigned size, bool *ok);

// The debugger's view of memory: which address space the side-effect-free
// reads above (and so memory.dump/peek, debug.disasm, debug.frame) see.
// LISA_VIEW_CPU (the default) is what the CPU would see now; 0-3 reads
// through that context's segments; LISA_VIEW_PHYSICAL reads main memory by
// physical address.  A method that takes a context sets it around its reads
// and restores the previous view (the function returns it), so the setting
// never outlives one request.
#define LISA_VIEW_CPU      LISA_CTX_CPU
#define LISA_VIEW_PHYSICAL 4
int lisa_mmu_debug_view_set(int view);

// Side-effect-free debug write (memory.poke): write only when the access
// resolves to main RAM; never touch I/O (no strobes), ROM, or descriptors.
// Returns true if the value landed in RAM.
bool lisa_mmu_debug_write(uint32_t addr, unsigned size, bool supervisor, uint32_t value);

#endif // LISA_MMU_H
