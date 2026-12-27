// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// macio.h
// The mac-io core Grand Central (TNT) and Heathrow (Gossamer) share: the
// interrupt controller, the DBDMA engine's view of memory, the cells every
// mac-io island carries (the SWIM3 on its DBDMA channel, the DAVbus sound
// cell, MESH on its channel, the ESCC's DBDMA ports, VIA1 and the SCC) and
// the byte rows that reach them.  Each chip embeds a macio_t as its FIRST
// member, so a callback handed the chip (a board_io row's owner, an object's
// instance data) reaches the shared part by a cast.  What differs per chip
// is data: the number of interrupt banks, the DBDMA channel count and the
// channel -> source map, the channels and sources of each cell, and whether
// the chip sits behind a bridge that can reverse its byte lanes.
//
// The interrupt controller, per bank of 32 sources (Grand Central has one,
// Heathrow two; little-endian bit numbering):
//   Events  latches source rising edges, whatever the mask says (the mask
//           gates the CPU line, not the latch; Linux and Apple's drivers AND
//           Events with their own copy of the mask).  Writes change nothing:
//           every driver clears through Clear.
//   Mask    the per-source enables.
//   Clear   write-1-to-clear into Events, bit 31 excepted.  A write that
//           covers bit 31 also selects the clear mode from it: $80000000 is
//           the NanoKernel's mode acknowledge (mode 1), which clears no
//           device bits and drops the bank's output latch; MkLinux, Mac OS X
//           and Linux write the event bits themselves (mode 0, the power-on
//           mode).  A DBDMA channel's completion is a level held until its
//           Clear bit is written.
//   Levels  the live source picture, never latched; read-only.
// The CPU line:
//   mode 0  Events & Mask.  Live levels are not a term: unmasking a source
//           whose level is already up neither sets its event nor requests an
//           interrupt (the drivers re-trigger such a source in software for
//           that reason), and a deferred-service dispatcher that acknowledges
//           through Clear before its driver thread runs would livelock on a
//           line that followed a still-asserted level.
//   mode 1  Latch & Mask, the latch per source: set by any CHANGE of an
//           enabled source (assertion or deassertion) or an enabled event
//           edge, and by enabling a source whose event or level is pending;
//           cleared by the acknowledge.  The deassertion is how the
//           NanoKernel learns that a source went away.

#ifndef GS_MACHINES_PPC_MACIO_H
#define GS_MACHINES_PPC_MACIO_H

#include "board_io.h"
#include "davbus.h"
#include "escc_dbdma.h"
#include "irq_controller.h"
#include "ppc_build.h"
#include "swim3.h"
#include "swim3_dbdma.h"

#include <stdbool.h>
#include <stdint.h>

struct checkpoint;
struct config;
struct dbdma;
struct floppy;
struct mesh;
struct object;
struct object_emit;
struct pci_bus;
struct ppc;

// === Constants ==============================================================

#define MACIO_PIC_BANKS 2 // the most any mac-io chip here has (Heathrow)

// A bank's four registers, as offsets within its 16-byte block.
#define MACIO_INT_EVENTS 0x0u
#define MACIO_INT_MASK   0x4u
#define MACIO_INT_CLEAR  0x8u
#define MACIO_INT_LEVELS 0xCu

// The NanoKernel's mode acknowledge (see the file comment).
#define MACIO_INT_MODE_ACK 0x80000000u

// === Type Definitions =======================================================

// One interrupt bank's registers: plain data, saved by the chip
// (macio_pic_save).
typedef struct macio_pic_bank {
    uint32_t events;
    uint32_t mask;
    uint32_t levels; // live source levels
    uint32_t latch; // the mode-1 output latch, per source
    uint8_t mode1; // clear mode 1 selected
    uint8_t pad[3];
} macio_pic_bank_t;

// The SWIM3 cell: the shared SWIM3 model and its DBDMA port (the ring is
// checkpointed with the chip's prefix; the wiring is the build's).
typedef struct macio_fdc {
    swim3_t chip;
    swim3_dbdma_t port;
} macio_fdc_t;

// The DAVbus sound cell: its register block is the node's block, the host
// is wiring.
typedef struct macio_sound {
    davbus_host_t host; // first: its events' source is the cell's object
    davbus_t regs;
} macio_sound_t;

// The sound cell's parameters (object_emit_with): its DBDMA channels and
// codec variant.
typedef struct macio_sound_params {
    int out_chan;
    int in_chan;
    bool screamer; // Screamer (Heathrow) rather than AWACS
} macio_sound_params_t;

// The interrupt sources of the shared cells on this chip.
typedef struct macio_sources {
    int via1;
    int scca, sccb; // one per SCC channel
    int swim3;
    int mesh;
    int nmi; // the programmer's interrupt switch
} macio_sources_t;

// The DBDMA channels of the shared cells on this chip.
typedef struct macio_channels {
    int swim3;
    int mesh;
    int scca_tx, scca_rx; // channel B's are two above each
} macio_channels_t;

// The shared part of a mac-io chip: the first member of tnt_gc_t and
// gos_heathrow_t.
typedef struct macio {
    macio_pic_bank_t pic[MACIO_PIC_BANKS]; // saved by the chip

    // --- As built: never checkpointed -------------------------------------
    const char *chip; // "Grand Central", "Heathrow" (logs)
    struct log_gate *log; // the chip's own gate: the shared cells log as that chip's class
    int banks; // 1 or 2
    int dbdma_channels;
    int (*dbdma_source)(int chan); // a channel's interrupt source; NULL = the channel number
    uint32_t dbdma_levels[MACIO_PIC_BANKS]; // the sources that are DBDMA completion levels
    macio_sources_t src;
    macio_channels_t chan;
    struct ppc *cpu; // whose external interrupt the controller drives
    struct pci_bus *lane_bus; // the bridge bus whose lane mode the island and its DMA follow; NULL = never reversed
    // Its cells (typed pointers to its children; the core's low-speed chips
    // are moved under it by the family).
    ppc_core_t core;
    struct dbdma *dbdma;
    struct floppy *floppy;
    macio_fdc_t *fdc;
    macio_sound_t *snd;
    struct mesh *mesh; // NULL where the board has none
    escc_dbdma_t escc_dma; // the ESCC's four DBDMA ports
    // Its byte decode: the chip's range table bound to its VIA and SCC.
    board_io_t io;
} macio_t;

// === Lifecycle ==============================================================

// The shared part's wiring, in the chip's construct: its name, banks, CPU,
// DBDMA channel count and source map.  Leaves the registers alone.
void macio_init(macio_t *m, const char *chip, int banks, struct ppc *cpu, int dbdma_channels,
                int (*dbdma_source)(int chan));

// The controller at power-on: everything masked, nothing latched, mode 0.
void macio_pic_reset(macio_t *m);

// The controller's registers into / out of the chip's block.
void macio_pic_save(const macio_t *m, struct checkpoint *cp);
void macio_pic_load(macio_t *m, struct checkpoint *cp);

// The cells' wiring, in the chip's connect: the DBDMA engine's memory port
// and completion interrupts, the SWIM3 on its channel, the sound cell on the
// engine, MESH (when there is one) on its channel and source, and the
// consistency check of the CPU line.
void macio_connect(macio_t *m, struct config *cfg);

// The PowerPC core's low-speed cells handed to the chip (the family's
// connect): the ESCC's DBDMA ports, and the VIA and SCC rows of its byte
// decode (the SCC's through `scc_port` on `scc_chip`, so a chip can gate the
// cell).  `model` names the machine for the decode's check.
void macio_take_core(macio_t *m, const ppc_core_t *core, const reg_port8_t *scc_port, void *scc_chip,
                     const char *model);

// === Interrupt controller ===================================================

// The sources of bank `b` requesting the CPU line.
uint32_t macio_pic_request(const macio_t *m, int b);

// Drive the CPU line from the banks.
void macio_pic_recompute(macio_t *m);

// Source `n` (bank n / 32) is at `level`.
void macio_set_source(macio_t *m, int n, bool level);

// An edge event on source `n` (no level is held).
void macio_pulse_event(macio_t *m, int n);

// A bank's register at `reg` (MACIO_INT_*), little-endian value.  `top_lane`
// says whether a write covers bit 31 (a 32-bit write, or the byte lane that
// carries it): only such a write selects the clear mode.
uint32_t macio_pic_read(const macio_t *m, int b, uint32_t reg);
void macio_pic_write(macio_t *m, int b, uint32_t reg, uint32_t value, bool top_lane);

// The programmer's interrupt switch, held down while `down` (a level on the
// switch's source: the NanoKernel classifies it to the 68k NMI, IPL 7).  The
// profile's hook (hw_profile_t.interrupt_switch) for a mac-io machine.
void macio_interrupt_switch(struct config *cfg, bool down);

// The receivers of VIA1's and the SCC's interrupts (ppc_core_connect's
// context: the chip).  The SCC's lines are per channel.
void macio_via1_irq(void *chip, bool active);
void macio_scc_irq(void *chip, bool active);

// The object node's view (irq_controller.h); `ctx` is the chip.
uint32_t macio_obj_pending(void *ctx);
uint32_t macio_obj_enabled(void *ctx);
uint32_t macio_obj_active(void *ctx);
int macio_obj_ipl(void *ctx);
value_t macio_attr_events(struct object *self, const member_t *m);
value_t macio_attr_levels(struct object *self, const member_t *m);
value_t macio_attr_mask(struct object *self, const member_t *m);
value_t macio_attr_latch(struct object *self, const member_t *m);
value_t macio_attr_clear_mode(struct object *self, const member_t *m);
value_t macio_attr_events2(struct object *self, const member_t *m);
value_t macio_attr_levels2(struct object *self, const member_t *m);
value_t macio_attr_mask2(struct object *self, const member_t *m);
value_t macio_attr_latch2(struct object *self, const member_t *m);
value_t macio_attr_active2(struct object *self, const member_t *m);

// The irq_controller ops of a chip named CHIP.
#define MACIO_IRQ_OPS(CHIP)                                                                                            \
    {.chip = (CHIP),                                                                                                   \
     .pending = macio_obj_pending,                                                                                     \
     .enabled = macio_obj_enabled,                                                                                     \
     .active = macio_obj_active,                                                                                       \
     .ipl = macio_obj_ipl}

#define MACIO_RO_ATTR(NAME, GET, FLAGS, DOC)                                                                           \
    {                                                                                                                  \
        .kind = MK_ATTR,                                                                                               \
        .name = (NAME),                                                                                                \
        .doc = (DOC),                                                                                                  \
        .attr = {.type = VK_UINT, .presentation_flags = (FLAGS), .get = (GET), .set = NULL} \
},

// The controller's members, bank 1 (sources 0-31), for a chip's member table
// (OPS from MACIO_IRQ_OPS).
#define MACIO_PIC_MEMBERS(OPS)                                                                                         \
    IRQ_CONTROLLER_MEMBERS(OPS)                                                                                        \
    MACIO_RO_ATTR("events", macio_attr_events, VFLAG_HEX, "Edge-latched source rising edges (sources 0-31)")           \
    MACIO_RO_ATTR("source_levels", macio_attr_levels, VFLAG_HEX, "Live source picture, never latched")                 \
    MACIO_RO_ATTR("mask", macio_attr_mask, VFLAG_HEX, "Per-source enables")                                            \
    MACIO_RO_ATTR("latch", macio_attr_latch, VFLAG_HEX, "Mode-1 per-source output latch")                              \
    MACIO_RO_ATTR("clear_mode", macio_attr_clear_mode, 0,                                                              \
                  "0 = power-on (events & mask); 1 = NanoKernel acknowledge (latch & mask)")

// The second bank's (sources 32-63).
#define MACIO_PIC_BANK2_MEMBERS                                                                                        \
    MACIO_RO_ATTR("events2", macio_attr_events2, VFLAG_HEX, "Bank 2 edge-latched events (sources 32-63)")              \
    MACIO_RO_ATTR("levels2", macio_attr_levels2, VFLAG_HEX, "Bank 2 live source picture")                              \
    MACIO_RO_ATTR("mask2", macio_attr_mask2, VFLAG_HEX, "Bank 2 per-source enables")                                   \
    MACIO_RO_ATTR("latch2", macio_attr_latch2, VFLAG_HEX, "Bank 2 mode-1 output latch")                                \
    MACIO_RO_ATTR("active2", macio_attr_active2, VFLAG_HEX,                                                            \
                  "Bank 2 sources requesting the CPU line (pending/enabled/active cover bank 1; ipl both)")

// === Island =================================================================

// Is the bridge in front of the chip reversing its byte lanes right now?
bool macio_lanes_reversed(const macio_t *m);

// The byte rows every mac-io island has (board_io.h row callbacks; the row's
// owner is the chip).  DBDMA: byte k of a channel's little-endian register,
// the row's offset the channel window's.  SWIM3: a BOARD_IO_STRIDE_16 row.
// MESH and the ESCC: the row's offset is the cell's.
uint8_t macio_dbdma_read8(void *owner, uint32_t win_off, uint32_t addr);
uint8_t macio_swim3_read(void *owner, uint32_t reg, uint32_t addr);
uint8_t macio_swim3_peek(void *owner, uint32_t reg, uint32_t addr);
void macio_swim3_write(void *owner, uint32_t reg, uint32_t addr, uint8_t value);
uint8_t macio_mesh_read(void *owner, uint32_t win_off, uint32_t addr);
uint8_t macio_mesh_peek(void *owner, uint32_t win_off, uint32_t addr);
void macio_mesh_write(void *owner, uint32_t win_off, uint32_t addr, uint8_t value);
uint8_t macio_escc_read(void *owner, uint32_t win_off, uint32_t addr);
uint8_t macio_escc_peek(void *owner, uint32_t win_off, uint32_t addr);
void macio_escc_write(void *owner, uint32_t win_off, uint32_t addr, uint8_t value);

// === The cells (machine_build.h) ============================================

// The DBDMA engine object (`dma`): params point to the channel count (int).
extern const struct object_build_ops macio_dbdma_build;

// The SWIM3 cell's class (`floppy.fdc`).
extern const struct class_desc macio_fdc_class;

// The sound cell (`sound`, a node of sound_class_named("davbus")): params are
// a macio_sound_params_t.
extern const struct object_build_ops macio_sound_build;

#endif // GS_MACHINES_PPC_MACIO_H
