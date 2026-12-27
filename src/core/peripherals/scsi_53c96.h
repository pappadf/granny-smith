// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// scsi_53c96.h
// NCR 53C96 Advanced SCSI Controller — the Quadra generation's SCSI chip,
// machine-independent so the later 68040/early-PowerPC machines can reuse it.
//
// Scope: the chip register file with data-manual-faithful reset and
// interrupt semantics (NCR 53C94/95/96 Data Manual ch. 4/5) — enough for the
// boot ROM's controller probe and bus scan: chip reset, NOP, flush FIFO,
// SCSI bus reset, enable/disable selection, and the select sequences ending
// in a selection time-out interrupt when no target responds; plus the
// attachment to the shared bus/target/CD-ROM model and the TurboSCSI
// pseudo-DMA path.

#ifndef SCSI_53C96_H
#define SCSI_53C96_H

#include "checkpoint.h"
#include "line.h"
#include "reg_port.h"

#include <stdbool.h>
#include <stdint.h>

struct scheduler;
struct scsi;
struct memory_interface;

typedef struct scsi_53c96 scsi_53c96_t;

// Create a controller instance.  `clock_hz` scales the selection time-out
// (register value × 8192 × clock-conversion / clock).
scsi_53c96_t *scsi_53c96_init(struct scheduler *sched, uint32_t clock_hz);
// Load a saved chip over one as built (scsi_53c96_checkpoint's block).
void scsi_53c96_load(scsi_53c96_t *c, checkpoint_t *cp);
void scsi_53c96_delete(scsi_53c96_t *c);
void scsi_53c96_checkpoint(scsi_53c96_t *c, checkpoint_t *cp);

// The INT output (line.h), active high: the board connects its receiver
// (line_connect); a load restores it with the chip and calls nobody.
line_t *scsi_53c96_irq_line(scsi_53c96_t *c);

// Register file access (reg = A3..A0, i.e. the byte offset already divided
// by the board's 16-byte spacing).
uint8_t scsi_53c96_read(scsi_53c96_t *c, uint32_t reg);
// The same register without the read's side effects (FIFO pop, INT clear).
uint8_t scsi_53c96_peek(scsi_53c96_t *c, uint32_t reg);
void scsi_53c96_write(scsi_53c96_t *c, uint32_t reg, uint8_t value);

// Hardware reset (power-on / RESET line).
void scsi_53c96_reset(scsi_53c96_t *c);

// Attach the bus/target model (scsi_bus.c): select sequences reach real
// targets, transfer commands move data through the shared buffer, and
// the pseudo-DMA aperture below carries the payload.
void scsi_53c96_attach_bus(scsi_53c96_t *c, struct scsi *bus);
// The bus it drives (NULL: none attached).
struct scsi *scsi_53c96_bus(const scsi_53c96_t *c);

// TurboSCSI pseudo-DMA aperture: the CPU moves 16-bit words (or bytes)
// through this port while a DMA Transfer Information command is active.
// Not bus-mastering (Trap 1) — the CPU is the mover; DAFB only supplies
// the DRQ-gated acknowledge timing, which this functional model always
// satisfies immediately (the data is buffer-backed).
uint16_t scsi_53c96_pdma_read16(scsi_53c96_t *c);
uint8_t scsi_53c96_pdma_read8(scsi_53c96_t *c);
// The aperture's next word/byte, consuming nothing (an inspection).
uint16_t scsi_53c96_pdma_peek16(scsi_53c96_t *c);
uint8_t scsi_53c96_pdma_peek8(scsi_53c96_t *c);
void scsi_53c96_pdma_write8(scsi_53c96_t *c, uint8_t value);

// The aperture is drained by a DMA engine (AMIC, Grand Central's DBDMA)
// rather than the CPU: every byte of a transfer moves through DREQ/DACK, so
// an odd count leaves no residual byte in the FIFO.  Board wiring, set once
// at construction.
void scsi_53c96_set_bus_master(scsi_53c96_t *c, bool bus_master);

// Live DRQ output (for the TurboSCSI DRQ-status bit).
bool scsi_53c96_dreq(scsi_53c96_t *c);

// The same as a computed line, for a receiver that pulls it (the DAFB's
// TurboSCSI readback, the IOSB's VIA2 IFR shadow, the AV's PSC).
const line_t *scsi_53c96_dreq_line(scsi_53c96_t *c);

// True while the last bytes of a short DMA read sit in the FIFO with the target
// already past DATA IN: payload a DMA engine still moves, though the bus phase
// no longer says so.
bool scsi_53c96_dma_read_tail(const scsi_53c96_t *c);

// The target left the data phase with a DMA read still armed — a short
// transfer.  For a bus master the phase change is visible before the chip is
// asked for another byte, so the master calls this to let the chip terminate
// the command the way real hardware does.
void scsi_53c96_dma_short_transfer(scsi_53c96_t *c);

// The rule a bus-master pump applies when its byte loop stops: did it stop
// because the TARGET ran out, rather than because the pump did?
// scsi_53c96_dma_pump asks it after every pass:
//
//   `moved`      bytes this pass actually transferred
//   `mem_to_scsi` the channel's direction (true = writing the target)
//   `phase_ok`   the pump's data-phase gate, re-read after the loop
//
// It is a no-op unless all three say the target quit mid-read with DREQ still
// up, and the chip checks its own transfer mode on top of that.
void scsi_53c96_dma_end_if_short(scsi_53c96_t *c, int moved, bool mem_to_scsi, bool phase_ok);

// ---- The bus-master DMA pump ------------------------------------------------
//
// A board that drives this chip from its own DMA channel (the PDM's AMIC, the
// AV's PSC) runs one pump: every SCSI_53C96_DMA_PUMP_NS while the channel is
// armed, a pass moves up to SCSI_53C96_DMA_PUMP_MAX bytes between the chip's
// FIFO and memory, by DREQ/DACK, functionally.  The pass is the chip's; the
// board supplies the memory side (the sink) and owns the event that paces it,
// arming it idempotently (an already-pending pass keeps its cadence) and
// re-arming while its channel is armed.
#define SCSI_53C96_DMA_PUMP_NS  10000.0 // 10 us between passes
#define SCSI_53C96_DMA_PUMP_MAX 2048 // bytes per pass (a CD sector burst)

// The memory side of a pump pass: the board's DMA channel (`ctx`).
typedef struct scsi_53c96_dma_sink {
    // The channel's direction now: 1 device to memory, 0 memory to device,
    // -1 not armed.  Asked again after every byte (a channel can reach its
    // terminal count mid-pass).
    int (*dir)(void *ctx);
    // May the channel move a byte now?  Asked before the chip gives or takes
    // one, so a refusal (a bus error, an address outside RAM) stops the pass
    // with the byte still in the FIFO.
    bool (*ready)(void *ctx);
    // A byte the chip delivered, stored to memory; false stops the pass.
    bool (*put)(void *ctx, uint8_t byte);
    // A byte from memory for the chip; false stops the pass.
    bool (*get)(void *ctx, uint8_t *byte);
} scsi_53c96_dma_sink_t;

// One pump pass.  Bytes move only while the bus is in a phase whose payload
// the DMA engine carries (DATA IN/OUT, and COMMAND: a DMA-mode select streams
// the CDB through the same engine), or while a short read's tail is still in
// the FIFO, and DREQ is up.  STATUS and the MESSAGE phases are the CPU's
// through the FIFO: pumping there would steal the bytes the driver is about
// to read, and DREQ alone stays true across a phase change.  Applies the
// short-transfer rule (scsi_53c96_dma_end_if_short) when the loop stops.
// Returns the bytes moved.
int scsi_53c96_dma_pump(scsi_53c96_t *c, const scsi_53c96_dma_sink_t *sink, void *ctx);

// The chip as a register port: `reg` is the register file's four select
// pins, and a /DACK cycle is the pseudo-DMA port.  Byte cycles only -- its
// decoder splits wider accesses -- and a peek has none of a read's side
// effects.
extern const reg_port8_t scsi_53c96_reg_port;

#endif // SCSI_53C96_H
