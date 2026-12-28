# The IIfx SCSI DMA wrapper

`src/machines/oss/iifx_scsi_dma.c` and `iifx_scsi_dma.h` model the IIfx's
SCSI DMA wrapper (343S0064-A) around the 5380: `machine.scsi_dma`, a
register port the IIfx's I/O island decodes (the register is the offset in
the `$50F08000` window), with the 5380's /IRQ and DRQ lines as its inputs
and a gated /INT output the board routes to OSS source 9. Hardware
reference: [scsi-dma.md](../../../reference/machines/iifx/scsi-dma.md); the
machine is [oss.md](oss.md).

## 1. Responsibilities & design

The wrapper serves two kinds of client through one chip. Mac OS drives the
5380 in pseudo-DMA and handshake (iHSKEN) mode: Apple disabled bus-master
SCSI DMA under Mac OS on the IIfx, though the universal SCSI Manager of
Mac OS 7 still calls `FastReadOSS` and `FastWriteOSS` on every machine that
reports `sSCSIDMAExists`. A/UX is the shipping OS that uses the bus-master
engine, for both directions and for scattered multi-page transfers. A change
made for one path must keep the other working.

The model exposes:

- the polled 5380 aperture at `$50F0A000`, with the standard 5380 register
  semantics;
- the pseudo-DMA read and write apertures at `$50F0C000` / `$50F0D000`, one
  byte at a time through the 5380's data path;
- the wrapper's register file at `$50F08080`–`$50F081FF` (DCTRL, DCNT,
  DADDR, DTIME, TEST), with the 5380 passed through at offsets
  `$00`–`$7F`;
- the bus-master engine (§3.1);
- the 5380's /IRQ routed to OSS source 9 through `INTREN`.

## 2. Key types & files

| Name | What it is |
|---|---|
| `iifx_scsi_dma.c` / `iifx_scsi_dma.h` | the wrapper, its register port (`iifx_scsi_dma_reg_port`), its engine |
| `iifx_scsi_dma_int` (`iifx.c`) | the board's receiver for the gated interrupt |

## 3. Behaviour/algorithms

### 3.1 The bus-master engine

A write to `sIDMArx` (`$70`, data in) or `sDMAtx` (`$50`, data out) with
`DCTRL.DMAEN` set starts the engine. It moves `sDCNT` bytes between the 5380
and RAM at the physical address in `$100`, auto-incrementing its internal
address counter, and on success leaves `sDCNT` zero and `DMAEN` clear and
asserts OSS source 9 if `INTREN` is set. It drives the physical memory bus —
A/UX hands it a `realvtop` physical address, so the CPU's MMU is not in the
path — reloads the `$140` watchdog on activity (`TIMEP` on a stall) and sets
`DMABERR` on a faulting access.

### 3.2 Scattered transfers

A/UX does scatter-gather by re-arming the engine per page, relying on the
auto-incrementing address counter to continue across segments. Three rules
make it work:

- `/REQ` stays asserted while the inbound buffer is not empty, so a
  multi-segment read re-arms for each page;
- a data-out command is not completed on a mid-transfer segment EOP, so a
  multi-segment write re-arms for each source page;
- the engine's first data-out byte supersedes the iHSKEN primer.

Without them A/UX gets only the first page of a scattered read, and writes
shifted data. The read and write failures are the same missing re-arm seen
from both directions; the engine never reads the SCSI command (it cannot see
the CDB), and nothing in the model does.

## 4. Object-model / shell surface

`machine.scsi_dma`, with the wrapper's registers; `log.set
class=iifx_scsi_dma`.

## 5. Checkpointing

The wrapper's block holds its register file and the engine's state; the
5380 is `machine.scsi`'s block.

## 6. Testing

`iifx-aux3-x11` (A/UX boots and runs X11 over scattered reads and writes),
`suite-iifx` and `iifx-install-76` (the Mac OS pseudo-DMA path).

The SCSI path is timing-sensitive: a breakpoint or logpoint changes the
interrupt timing enough to move or hide a failure. Diagnose it with
event-gated logging rather than breakpoints, and with a fresh copy of the
disk image per run, since a faulty write persists into the image.

## 7. Known debts

None recorded.

## 8. See also

- [oss.md](oss.md) — the machine
- [core/peripherals/scsi.md](../../core/peripherals/scsi.md) — the 5380
