# NCR 53C96 SCSI Controller (+ TurboSCSI pseudo-DMA)

The **NCR 53C96** Advanced SCSI Controller is the Quadra generation's
SCSI chip, implemented machine-independently in
[src/core/peripherals/scsi_53c96.c](../../../../src/core/peripherals/scsi_53c96.c) /
[scsi_53c96.h](../../../../src/core/peripherals/scsi_53c96.h). It is the
protocol front-end over the shared bus/target/CD-ROM model in
[scsi_bus.c](../../../../src/core/peripherals/scsi_bus.c), reached through
the bus's external-initiator API (`scsi_external_*`) — there is no NCR
5380 register file on this family, and the 5380 path is untouched.
(`scsi.c` is the 5380; the bus is `scsi_bus.c`, the file this chip talks
to.)

Ground truth: the NCR 53C94/95/96 Data Manual (register semantics,
reset/interrupt behaviour) plus the boot ROM's and System 7.1 SCSI
Manager's observed command flows. The chip's hardware reference page is
[ncr-53c96.md](../../../reference/hardware/scsi/ncr-53c96.md) (section 2
for the register file, section 3.8 for the TurboSCSI aperture); this
document covers the emulator's model.

## 1. Responsibilities & design

The chip is a protocol front end and nothing more: it holds the register
file, the FIFO and the command sequencer, and drives the shared SCSI bus as
an external initiator. Targets, the bus phases and the CD-ROM model are
the bus's ([scsi.md](scsi.md)). Board-specific parts — the TurboSCSI
aperture's decode, the DMA channel behind the pump, the clock and whether
the board bus-masters — come from the board as parameters and a sink.

## 2. Key types & files

| File | Holds |
|---|---|
| `src/core/peripherals/scsi_53c96.c`, `scsi_53c96.h` | `scsi_53c96_t`, the register file and sequencer, the pseudo-DMA aperture, the bus-master DMA pump (`scsi_53c96_dma_pump`, `scsi_53c96_dma_sink_t`), checkpoint |
| `src/core/peripherals/scsi_bus.c` | the shared bus and its external-initiator API (`scsi_external_*`) |
| `src/machines/runtime/chip_classes.c` | `ncr53c96_class`: the chip as an object, its reset, save and load |

## 3. Behaviour

### 3.1 Chip model

- Full register file: chip reset, NOP, flush FIFO, SCSI bus reset,
  enable/disable selection, select sequences (with/without ATN, DMA
  variants), Transfer Information, ICCS, message-accepted.
- Reset Chip (and the hardware reset) follows the manual's reset table:
  Config 1's mode bits and Config 2 and 3 clear (Config 1's bus ID, bits
  2–0, survives every reset), the clock conversion factor returns to
  2, the synchronous period to 5.  The manual's lock until a NOP is
  written is **not modelled**: the 8500's Open Firmware 1.0.5 writes Reset
  Chip, Flush FIFO and a select with no NOP, and starts from a disc on
  this chip, so the next command is taken whatever it is.
- During a DMA read the transfer counter is the chip's SCSI-side count:
  in asynchronous initiator data-in it decrements as each byte comes off
  the bus into the FIFO, not as the byte leaves it, so the chip runs up
  to a FIFO's worth (16 bytes) ahead of the drain, whether the CPU drains
  it through the aperture or a DMA engine does.  The model keeps the
  bytes in the target's buffer until they are drained and derives the
  chip's view from them (`data_in_lead`): the FIFO flags read the bytes
  the chip would hold (the counted bytes still to drain, at most 16 and
  at most what the target has to send), the counter reads the rest, and
  Terminal Count (Status bit 4) is set when that counter is zero.  A read
  of up to 16 bytes therefore reports TC at once, a longer one when its
  last 16 bytes are in the FIFO, and a short transfer (the target has less
  than the count) leaves TC clear with the counter at the shortfall.  Once
  a short read's remainder fits the FIFO the chip has all of it and the
  target moves on to STATUS: the model moves those bytes into the FIFO and
  lets the bus advance (`data_in_short_tail`); DREQ stays up, the aperture
  and the FIFO register drain them, the bus-master pump keeps moving them
  past the phase change (`scsi_53c96_dma_read_tail`), and the completion
  interrupt is posted when the FIFO is empty.  The
  polled pseudo-DMA read loop of the PDM ROM (the 5200/6200 and the
  Workgroup Server 9150 ROMs carry the same code) depends on it: it moves 16 or 8 bytes while the FIFO flags show them and
  leaves for its tail drain on INT, TC or a phase change, so with 1 to 7
  bytes left only TC or the phase change gets it out (Mac OS 8.1's 36-byte
  INQUIRY of the CD on a Power Macintosh 6100, and its short INQUIRYs in
  MacTest Pro's device survey).  Synchronous data-in, which counts on DACK,
  is not modelled: no guest in the corpus negotiates it on this chip.
  The completion interrupt still waits for the drain (see the residual
  rule below), as if the drain always kept up with the target.
- Select-with-ATN discards the selection's message bytes (an IDENTIFY in
  every guest observed), select-and-stop returns in COMMAND, and there is
  no MESSAGE OUT phase, so SDTR or ABORT cannot be expressed on this
  front-end.  No guest in the corpus issues Select-with-ATN-and-stop or
  ATN3.
- An initiator command (Transfer Information, ICCS, Message Accepted)
  issued with no target connected — the bus free, as it always is on an
  empty chain — is an illegal command: it posts the illegal-command
  interrupt, which is what a driver probing an empty chain sees.
  Reselect (target role) is illegal too.
- Selection time-outs scale from the register value ×8192 ×
  clock-conversion / clock (the bus's `select_timeout` event).
- INT is a level output (VIA2 CB2 on the Quadras; the towers wire-OR two
  controllers), a line the board connects once (`scsi_53c96_irq_line`)
  whose level is computed from the chip's saved `int_line`: loading the
  chip's block restores it, and nothing is re-driven.

### 3.2 TurboSCSI pseudo-DMA

The pseudo-DMA aperture (island `$F100` / `$F502`) is **not
bus-mastering**: the CPU moves 16-bit words (or bytes) through the port
while a DMA Transfer Information command is active; DAFB only supplies
the DRQ-gated acknowledge timing, which the functional model satisfies
immediately (`scsi_53c96_dreq` feeds DAFB's control-register bit 9
readback). The transfer counter is lazy/counter-driven — there is no
holding buffer.

The 68K islands (MCU, MEMC, AV) reach the chip through its register port
(`scsi_53c96_reg_port`, slots `BOARD_DEV_SCSI96` / `BOARD_DEV_SCSI96_EXT`):
the register window is a `BOARD_IO_REG` row (A3-A0 on A7-A4), and the
pseudo-DMA aperture a `BOARD_IO_DACK` row, whose /DACK cycles are the port's
`dack_read` / `dack_write`.

### 3.3 Behaviours the Mac software pins

Four subtleties, each unit-pinned in `tests/unit/suites/scsi96/`, that the
System 7.1 hard-disk boot depends on:

1. **Odd-length FIFO residual.** The chip reserves the trailing byte of
   an odd transfer in its FIFO: the completion interrupt fires when the
   counter reaches `count & 1`, and the last byte is read from the FIFO
   register — not the aperture. (The ROM's Duff's-device drain reads 255
   words through the aperture, waits for INT, then `MOVE.B` from the
   FIFO.) The residual is moved into the FIFO, and the target allowed to
   advance, *before* the interrupt posts: the System 7.5 SCSI Manager
   records the bus phase at that interrupt and otherwise waits forever
   for a phase change (seen on the MEMC Quadras, whose longword BIOS
   drain leaves odd residuals). A board whose DMA engine drains the port
   (the `bus_master` parameter of its `scsi` node, applied with
   `scsi_53c96_set_bus_master`: PDM's AMIC, TNT's DBDMA)
   has no residual: every byte moves through DREQ/DACK.
2. **Command-phase Transfer Information.** The SCSI Manager selects
   without ATN, then issues non-DMA Transfer Info in COMMAND phase to
   feed the CDB from the FIFO.
3. **Live-phase status register.** The status register's low 3 bits are
   combinational from the bus phase lines — refreshed on every read; the
   SCSI Manager polls for COMMAND phase without issuing another command.
4. **Flush FIFO does not abandon a paused DMA select.** The System's HD
   driver pauses a DMA-select in COMMAND phase, flushes the FIFO, then
   pushes the CDB byte-wise through the pseudo-DMA aperture. Flush
   clears the FIFO only — inventing an `xfer_mode` reset here silently
   dropped CDBs and surfaced hundreds of millions of instructions later
   as a CommToolbox null-dispatch crash.

### 3.4 The bus-master DMA pump

The boards that drive the chip from their own DMA channel (the PDM's AMIC,
the AV's PSC) share one pump, `scsi_53c96_dma_pump`.  Each pass moves up to
2,048 bytes (`SCSI_53C96_DMA_PUMP_MAX`) between the FIFO and memory while
the bus is in DATA IN, DATA OUT or COMMAND (a DMA-mode select streams the
CDB through the engine), or while a short read's tail is still in the FIFO,
and DREQ is up; STATUS and the MESSAGE phases are the CPU's.  After the loop
it applies the short-transfer rule (`scsi_53c96_dma_end_if_short`).  The
board supplies the memory side as a sink (`scsi_53c96_dma_sink_t`: the
channel's direction, whether it can move a byte now, and the byte movers)
and owns the event that runs a pass every 10 µs (`SCSI_53C96_DMA_PUMP_NS`):
armed idempotently when the guest touches the channel, re-armed while the
channel is armed.

## 4. Object-model / shell surface

The chip is an `ncr53c96` object with role `scsi_controller`, built by
each board that has one; the bus's targets hang under it with the shared
SCSI device surface ([scsi.md](scsi.md)). The class has no members of its
own. On /RESET the chip clears its configuration and FIFO, then resets
the bus it drives.

## 5. Checkpointing

`scsi_53c96_checkpoint` saves the chip's plain-data prefix, up to its
first host pointer; `scsi_53c96_load` reads it back into the chip as
built, so the pointers and the board's parameters (the clock,
`bus_master`) stay as the build made them. Nothing is normalised: a
transfer in flight — even mid-pseudo-DMA burst — resumes at the next
aperture access or DMA step from `xfer_mode`, the counter, the FIFO and
the bus's buffer.

The object's block is the bus it drives (targets and selection) followed
by the chip, as the 5380's block holds its bus; a chip with no bus saves
itself alone.

## 6. Testing

- `tests/unit/suites/scsi96` drives the chip against the shared bus: the
  reset values, a select after Reset Chip with no NOP, select timeout, READ(6) in single, multi
  and partial blocks, the FIFO residual, the DMA preload, the short-transfer
  rule, terminal count, and short-read tails through the aperture and the
  FIFO register.
- The Quadra, WGS 9150 and PDM boots (`suite-quadra`, `suite-wgs9150`,
  `suite-pdm`) run it under the boot ROM and the System's SCSI Manager.

## 7. Known debts

None recorded.

## 8. See also

- [ncr-53c96.md](../../../reference/hardware/scsi/ncr-53c96.md) (reference): the chip (section 2 for the register file, section 3.8 for the TurboSCSI aperture).
- [scsi.md](scsi.md): the shared bus, targets and the 5380.
- [q700.md](../../machines/mcu/q700.md) (one controller) and [q900.md](../../machines/mcu/q900.md) (two): the Quadra wiring.
