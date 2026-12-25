# NCR 53C96 SCSI Controller (+ TurboSCSI pseudo-DMA)

The **NCR 53C96** Advanced SCSI Controller is the Quadra generation's
SCSI chip, implemented machine-independently in
[src/core/peripherals/scsi_53c96.c](../../../../src/core/peripherals/scsi_53c96.c) /
[scsi_53c96.h](../../../../src/core/peripherals/scsi_53c96.h). It is the
protocol front-end over the shared bus/target/CD-ROM model in
[scsi_bus.c](../../../../src/core/peripherals/scsi_bus.c), reached through
the bus's external-initiator API (`scsi_external_*`) — there is no NCR
5380 register file on this family, and the 5380 path is untouched.
(`scsi.c` is now the 5380 itself; the bus it used to contain was split
out into `scsi_bus.c`, which is the file this chip actually talks to.)

Ground truth: the NCR 53C94/95/96 Data Manual (register semantics,
reset/interrupt behaviour) plus the boot ROM's and System 7.1 SCSI
Manager's observed command flows. The chip's hardware reference page is
[ncr-53c96.md](../../../reference/hardware/scsi/ncr-53c96.md) (section 2
for the register file, section 3.8 for the TurboSCSI aperture); this
document covers the emulator's model.

## Chip model

- Full register file: chip reset, NOP, flush FIFO, SCSI bus reset,
  enable/disable selection, select sequences (with/without ATN, DMA
  variants), Transfer Information, ICCS, message-accepted.
- Reset Chip (and the hardware reset) follows the manual's reset table:
  Config 1's mode bits and Config 2 and 3 clear (Config 1's bus ID, bits
  2–0, survives every reset), the clock conversion factor returns to
  2, the synchronous period to 5, and the chip stays **locked until a NOP**
  is written — any other command is ignored (and logged) until then.
- Terminal Count (Status bit 4) is set when the transfer counter reaches
  zero on a bus-master board (the PDM's AMIC, the TNT's Grand Central), so
  a driver sampling Status mid-transfer sees the count still running and a
  short transfer ends with TC clear and the residual in the counter.  A
  CPU-drained DMA read (the Quadras' TurboSCSI) still reports TC from the
  moment it is armed: the ROM's polled drain tests TC before its MOVE.W
  loop, and the model has no DREQ timing to make the bit come true later.
  That one early bit is the known deviation.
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

## TurboSCSI pseudo-DMA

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

## Behaviours the Mac software pins

Four subtleties, each unit-pinned in `tests/unit/suites/scsi96/` and
found the hard way during the System 7.1 HD-boot bring-up:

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

## State

`scsi_53c96_checkpoint` saves the chip's plain-data prefix, up to its
first host pointer; `scsi_53c96_load` reads it back into the chip as
built, so the pointers and the board's parameters (the clock,
`bus_master`) stay as the build made them. Nothing is normalised: a
transfer in flight — even mid-pseudo-DMA burst — resumes at the next
aperture access or DMA step from `xfer_mode`, the counter, the FIFO and
the bus's buffer. Machine wiring: [q700](../../machines/mcu/q700.md)
one controller, [q900/q950](../../machines/mcu/q900.md) dual.
