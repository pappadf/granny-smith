// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// ppc_build.h
// The construction prefix every PowerPC Macintosh family shares (PDM, TNT,
// Gossamer): the memory map, the CPU and the scheduler on the PPC seam; the
// low-speed spine (RTC, SCC, AppleTalk, ImageWriter, VIA1); and ADB with the
// behavioral Cuda on that VIA1.  The 68k twin is m68k_board_core_children /
// _construct / _connect (m68k_board.c).
//
// Each object's checkpoint block is its class's, keyed by its path
// (checkpoint_blocks.h).  What differs per family is data: the page
// filler, CPI, the timebase rate, the board's PVR/HID1 straps, the SCC RTxC
// clock and the VIA1 / SCC callbacks.

#ifndef GS_MACHINES_RUNTIME_PPC_BUILD_H
#define GS_MACHINES_RUNTIME_PPC_BUILD_H

#include "checkpoint.h"

#include <stdbool.h>
#include <stdint.h>

struct cuda;
struct config;

// === Type Definitions =======================================================

// The per-family choices of the core step.
typedef struct ppc_core_opts {
    uint32_t cpi; // the scheduler's cycles per instruction
    uint32_t tb_hz; // the timebase/decrementer tick (the 601's RTC input)
    // The board's PVR and HID1 (PLL straps), parameters of the CPU when
    // `set_identity` is true.
    bool set_identity;
    uint32_t pvr, hid1;
    bool cuda_fw240; // the Cuda is the 341S0060 with firmware 2.40 (cuda_set_firmware_240)
} ppc_core_opts_t;

// The receivers of the SCC's and VIA1's interrupts (their context the
// family's receiver, ppc_core_connect), with the SCC's RTxC clock (PCLK is 15.6672 MHz on every board).
// VIA1's port B and shift register are Cuda's.
typedef struct ppc_lowspeed_opts {
    void (*scc_irq)(void *ctx, bool active);
    uint32_t scc_rtxc_hz;
    void (*via1_irq)(void *ctx, bool active);
} ppc_lowspeed_opts_t;

// === Operations =============================================================

// --- Built by the engine (machine_build.h) ----------------------------------

// The PowerPC core's devices a family keeps typed pointers to (its root's
// own children; ppc_core_construct fills them).
struct via;
struct scc;
struct rtc;
typedef struct ppc_core {
    struct via *via1;
    struct scc *scc;
    struct rtc *rtc;
    struct cuda *cuda; // the behavioral Cuda on VIA1, its ADB bus its child
} ppc_core_t;

// The machine's core objects, in the order they are built: memory, cpu (the
// core, with the board's straps and time-base tick from `o`), scheduler
// (`o->cpi`), rtc, serial (the SCC, its RTxC from `l`), via1 and the Cuda -- the
// low-speed cells of the board's I/O chip, which end up under it: `place`,
// that chip's path under the machine node (object_emit_child_at) -- and the
// AppleTalk link with its printers.
struct object;
struct object_emit;
struct machine_build_params;
void ppc_core_children(struct object_emit *e, const struct machine_build_params *p, const ppc_core_opts_t *o,
                       const ppc_lowspeed_opts_t *l, const char *place);

// The family construct's first step: the CPU's time base bound to the
// scheduler built after it (at the tick its parameters give), and the typed
// pointers to the core's cells (`out`).  `machine` is the machine node.
void ppc_core_construct(struct config *cfg, struct object *machine, ppc_core_t *out);

// The typed pointers to the core's cells (the children ppc_core_children
// emitted at the machine node `machine`), wherever they were placed.
void ppc_core_cells(struct config *cfg, struct object *machine, ppc_core_t *out);

// The family connect's share: the SCC's and VIA1's interrupts into their
// receiver `irq_rx` (the board's I/O chip), the Cuda on VIA1 keeping the RTC
// (Mode3Clock tick on: the guest clock lives behind Cuda RdTime/PRAM), and
// the AppleTalk connection on the SCC's LocalTalk channel with the
// ImageWriter.
void ppc_core_connect(struct config *cfg, const ppc_core_t *core, const ppc_lowspeed_opts_t *lowspeed, void *irq_rx);

#endif // GS_MACHINES_RUNTIME_PPC_BUILD_H
