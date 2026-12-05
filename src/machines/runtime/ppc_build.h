// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// ppc_build.h
// The construction prefix every PowerPC Macintosh family shares (PDM, TNT,
// Gossamer): the memory map, the CPU and the scheduler on the PPC seam; the
// low-speed spine (RTC, SCC, AppleTalk, ImageWriter, VIA1); and ADB with the
// behavioral Cuda on that VIA1.  The 68k twin is m68k_board_core_children /
// _construct / _connect (m68k_board.c).
//
// Each step registers its checkpoint parts as it builds them, with the same
// names in the same order the families used, so a checkpoint's layout is
// unchanged (machine_parts.h).  What differs per family is data: the page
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
    // Host-backed regions core code registers on the bus map (a card's VRAM
    // and declaration ROM) are filled through the family's page filler: no
    // 68k MMU owns a PowerPC machine's page table.
    void (*fill_page)(uint32_t page_index, uint8_t *host_ptr, bool writable);
    uint32_t cpi; // the scheduler's cycles per instruction
    uint32_t tb_hz; // the timebase/decrementer tick (the 601's RTC input)
    // The board's PVR and HID1 (PLL straps), written right after the CPU is
    // built (and restored) when `set_identity` is true.
    bool set_identity;
    uint32_t pvr, hid1;
} ppc_core_opts_t;

// The VIA1 callbacks (Cuda transport) and the SCC IRQ sink of the low-speed
// step, with the SCC's RTxC clock (PCLK is 15.6672 MHz on every board).
typedef struct ppc_lowspeed_opts {
    void (*scc_irq)(void *ctx, bool active);
    uint32_t scc_rtxc_hz;
    void (*via1_output)(void *ctx, uint8_t port, uint8_t value);
    void (*via1_shift_out)(void *ctx, uint8_t byte);
    void (*via1_irq)(void *ctx, bool active);
} ppc_lowspeed_opts_t;

// === Operations =============================================================

// --- Built by the engine (machine_build.h) ----------------------------------

// The objects every PowerPC board has, in the order they are built: memory
// (no bus-error watchdog: unanswered reads float to $FF), cpu (the profile's
// core), scheduler (`cpi`), rtc, serial (the SCC) and via1 -- the last three
// cells of the board's I/O chip, which the family moves under it: `place`,
// that chip's path under the machine node (object_emit_child_at).
struct object;
struct object_emit;
struct machine_build_params;
void ppc_core_children(struct object_emit *e, const struct machine_build_params *p, uint32_t cpi, const char *place);

// The family construct's first step: the machine's view of those objects
// (cfg->rtc, scc, via1), the page filler for host-backed regions, the board's
// identity straps and the timebase (`core`), the SCC's clocks and VIA1's
// exact clock and idle input levels (PB3 Cuda TREQ and the CA1/CB1/CB2 lines
// high), and the AppleTalk connection on the SCC's LocalTalk channel with
// the ImageWriter -- before the board's devices, which may bind to it.
// `machine` is the machine node.
void ppc_core_construct(struct config *cfg, struct object *machine, const ppc_core_opts_t *core,
                        const ppc_lowspeed_opts_t *lowspeed);

// The family connect's share: the SCC's and VIA1's handlers.
void ppc_core_connect(struct config *cfg, const ppc_lowspeed_opts_t *lowspeed);

// Before the engine destroys them: the AppleTalk connection and the printers
// go before the SCC, and the machine's view of the core objects goes.
void ppc_core_teardown(struct config *cfg);

// ADB and the behavioral Cuda on VIA1 (Mode3Clock tick on).  Returns the
// Cuda, or NULL (logged) when it cannot be built.
struct cuda *ppc_build_cuda(struct config *cfg, checkpoint_t *cp);

#endif // GS_MACHINES_RUNTIME_PPC_BUILD_H
