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
#include "object.h"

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
    // Mac OS keeps its PRAM in the RTC (the PDM boards): the RTC is built
    // with the configuration's records (mac_pram_seed); an Open Firmware
    // board's go into its NVRAM instead.
    bool seed_pram;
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
// own children; ppc_core_cells fills them).
struct via;
struct scc;
struct rtc;
typedef struct ppc_core {
    struct via *via1;
    struct scc *scc;
    struct rtc *rtc;
    struct cuda *cuda; // the behavioral Cuda on VIA1, its ADB bus its child
} ppc_core_t;

// The machine's core objects, in the order they are built: memory, scheduler
// (`o->cpi`), cpu (the core, with the board's straps and time-base tick from
// `o`; it attaches itself to the scheduler), rtc, serial (the SCC, its RTxC from `l`), via1 and the Cuda -- the
// low-speed cells of the board's I/O chip, which end up under it: `place`,
// that chip's path under the machine node (object_emit_child_at) -- and the
// AppleTalk link with its printers.
struct object;
struct object_emit;
struct machine_build_params;
void ppc_core_children(struct object_emit *e, const struct machine_build_params *p, const ppc_core_opts_t *o,
                       const ppc_lowspeed_opts_t *l, const char *place);

// The typed pointers to the core's cells (the children ppc_core_children
// emitted at the machine node `machine`), wherever they were placed.
void ppc_core_cells(struct config *cfg, struct object *machine, ppc_core_t *out);

// The family connect's share: the SCC's and VIA1's interrupts into their
// receiver `irq_rx` (the board's I/O chip), the Cuda on VIA1 keeping the RTC
// (Mode3Clock tick on: the guest clock lives behind Cuda RdTime/PRAM), and
// the AppleTalk connection on the SCC's LocalTalk channel with the
// ImageWriter.
void ppc_core_connect(struct config *cfg, const ppc_core_t *core, const ppc_lowspeed_opts_t *lowspeed, void *irq_rx);

// --- The family descriptor -------------------------------------------------

// What a PowerPC family is, as data: every PDM, TNT and Gossamer machine
// builds and connects through the one shared path (ppc_family_children,
// ppc_family_connect) with its family's descriptor.  The profile's `family`
// is the descriptor's `ops` (its first member), so the shared path finds the
// descriptor from the profile.
//
// The path: the core's children (ppc_core_children, its straps from
// `core_opts`, its low-speed cells placed under the I/O chip at `io_chip`),
// then the board (`emit_board`); at connect, the core's cells moved under the
// I/O chip (and the family's own moves, `place`), the debugger, the family's
// own wiring (`connect`), the core's cells handed to the I/O chip
// (`take_core`), the SCC's and VIA1's interrupts into it and the serial side
// (ppc_core_connect), the PCI slots' INT lines into it (`set_source`, where
// the family has PCI slots), and the frame tick: a VIA1 CA1 pulse -- the
// Cuda driver's init waits for a CA1 edge, and the boot hangs in InitADB
// without it -- then the family's `tick` (the cards' VBLs).
struct machine_build_params;
typedef struct ppc_family {
    object_build_ops_t ops; // first: the profile's family (PPC_FAMILY_OPS)
    const char *io_chip; // the I/O chip's path under the machine node ("board.amic", ...)
    const ppc_lowspeed_opts_t *lowspeed;
    // The core's straps for this machine.
    void (*core_opts)(const struct machine_build_params *p, ppc_core_opts_t *o);
    // The board object with its chips.
    void (*emit_board)(struct object_emit *e, const struct machine_build_params *p);
    // Optional: the family's own node moves once the core's cells are under
    // `io` (the I/O chip's node).
    void (*place)(struct config *cfg, struct object *machine, struct object *io);
    // Optional: the family's own wiring before the core is handed over.
    void (*connect)(struct config *cfg, const ppc_core_t *core, void *io);
    // The core's low-speed cells handed to the I/O chip (`io`, its state).
    void (*take_core)(void *io, const ppc_core_t *core, const char *model);
    // Interrupt source `n` of the I/O chip; NULL where the family has no PCI
    // slots (their INT lines name the source in the slot table).
    void (*set_source)(void *io, int n, bool level);
    // Optional: the frame tick's family share, after the VIA1 CA1 pulse.
    void (*tick)(struct config *cfg);
} ppc_family_t;

// The build operations every family's descriptor carries.
void ppc_family_children(const void *params, struct object_emit *e);
void ppc_family_connect(struct object *self, struct config *cfg);
#define PPC_FAMILY_OPS {.children = ppc_family_children, .connect = ppc_family_connect}

// The descriptor of the machine being built or run.
const ppc_family_t *ppc_family_of(const struct config *cfg);

// The I/O chip's state (the object at the descriptor's `io_chip`).
void *ppc_family_io(struct config *cfg);

#endif // GS_MACHINES_RUNTIME_PPC_BUILD_H
