# Grand Central — the TNT I/O controller

`src/machines/tnt/grand_central.c` models Grand Central (343S1125), the I/O
controller behind every non-video device on the TNT boards: a 128 KB
little-endian island at `$F3000000`, the base of Bandit 1's pass-through
memory window (`machine.board.pci_bridge[0].gc`, class `grand_central`).
Its interrupt controller, DBDMA port and shared cells are the mac-io core
([macio.md](../ppc/macio.md)); the NVRAM part is `src/machines/ppc/nvram8k.c`
with its factory store in `of_nvram.c`. Hardware reference:
[grand-central.md](../../../reference/machines/tnt/grand-central.md),
[dbdma.md](../../../reference/machines/tnt/dbdma.md).

## 1. Responsibilities & design

Grand Central sits behind a big-endian bus with no lane swapper. Its
32-bit registers (the interrupt block, DBDMA, BoxID) are swapped at the
model's edge (`TNT_LE32`); its byte-wide cells sit on `$10` centres (VIA1 on
`$200`) and take byte accesses only, a wider access logging and reading open
bus. The byte cells decode through one range table (`gc_io_ranges`) on the
shared I/O engine (`machines/runtime/board_io.c`); the board deltas are row
guards, so each block and its guard are written once for reads and writes:

| Offset | Cell | Model |
|---|---|---|
| `+$00020` | interrupt block | [macio.md](../ppc/macio.md) §3.1 |
| `+$08000` | DBDMA channels 0–10, `+$100` each | `core/peripherals/dbdma.c` |
| `+$10000` | 53C94, the external SCSI bus | `scsi_53c96.c`, `gc.scsi[0]` |
| `+$11000` | MACE Ethernet | [tnt.md](tnt.md) §3.7 |
| `+$12000` / `+$13000` | SCC legacy / ESCC native aperture | `scc.c`, `ppc/escc_dbdma.c` |
| `+$14000` | AWACS | the mac-io sound cell |
| `+$15000` | SWIM3 | the mac-io floppy cell, DBDMA channel 1 |
| `+$16000` | VIA1 and Cuda, 16 registers on `$200` centres | `via.c`, `cuda.c` |
| `+$18000` | MESH, the internal SCSI bus (Macintosh boards) | `scsi_mesh.c`, `gc.scsi[1]` |
| `+$19000` | Ethernet address PROM (`tnt_eprom_fill`; through the GBUS, with the MP doorbell, on the Network Servers) | [tnt.md](tnt.md) §3.7, [gbus.md](gbus.md) |
| `+$1A000` | BoxID | §3.2 |
| `+$1B000` | the RAMDAC port | Control's RaDACal ([control.md](control.md)) or Platinum's DACula ([platinum.md](platinum.md)) |
| `+$1C000`, `+$1E000` | the Network Servers' LCD and Board Register 2 | [gbus.md](gbus.md) |
| `+$1E000` (8500, 8600) | Board Register 2: the TV-out plug sense, both jacks always empty (byte 0 = `$C0`) | `gc_tv_sense_read` |
| `+$1D000` / `+$1F000` | NVRAM bank port / data window | §3.3 |

An aperture with no model behind it logs and reads open bus. The
little-endian longword blocks have their own 32-bit path (`gc_access32`).

Grand Central is also a PCI device on Bandit 1's bus; its config header
carries Apple's identity, `$106B:$0002`, class `$FF0000`
(`tnt_gc_pci_attach`).

## 2. Key types & files

| Name | What it is |
|---|---|
| `tnt_gc_t` | the chip: `macio_t` first, then BoxID, the NVRAM, the SCSI cells, the RAMDAC hook (`tnt_dac_ops_t`), the GBUS |
| `tnt_gc_io_install` | the island's range table |
| `tnt_gc_read8/32`, `tnt_gc_write8/32`, `tnt_gc_peek8/32` | the island's faces |
| `tnt_gc_boxid` | BoxID from the board straps and the seated slots |
| `tnt_gc_take_core` | the shared Cuda, VIA1 and SCC wired into the island |
| `tnt_gc_set_source` | a source's level, for the slots and the cells |

## 3. Behaviour/algorithms

### 3.1 DBDMA channels

Channel *n* raises Grand Central source *n*. Channel 1 is the SWIM3,
2/3 MACE, 4–7 the ESCC (A transmit/receive, B transmit/receive, ports on
the SCC's data registers), 8/9 AWACS output and input, 10 MESH. MESH runs
its DATA, message, command and status phases over DMA, paced by REQ; a
short DATA OUT ends in a phase mismatch, and channel 10's s-bits carry the
chip's no-error, no-exception and sequence-running flags for DBDMA
conditions ([core/peripherals/scsi.md](../../core/peripherals/scsi.md)).

### 3.2 BoxID

`+$1A000` reads the board's strap (`tnt_board_desc_t`) with the slot
presence pins of the seated sockets in bits 0–5 ([tnt.md](tnt.md) §3.3).
Bit 8 idles high ([tnt.md](tnt.md) §3.4).

### 3.3 NVRAM

The 8 KB part is reached through a bank port at `+$1D000` and a 32-byte
data window at `+$1F000` on `$10` centres.

**A new part holds the store its firmware formats** (`of_nvram.c`). The map
is fixed, with no partition headers: POST's log at `$1000`, Mac OS
parameter RAM at `$1300`, Name Registry properties at `$1400`, Open
Firmware's variables at `$1800` behind a header (magic `$1275`, version 5,
8 pages) and a 16-bit checksum stored as `~(sum mod $FFFF)` over the 2 KB.
The factory store holds Open Firmware 1.0.5's defaults, byte for byte what
the firmware's own format pass writes on both TNT ROMs, and the ROM's
parameter-RAM defaults at `$1300`. With it the firmware skips its format
pass, and the first boot behaves like any later one. The Network Servers
start blank: their firmware's defaults are not characterised.

**The store follows the machine, not the process.** `machine.reset` and
`machine.restart` keep the part; `machine.boot` builds a new machine with a
new part. A run stopped part-way through Open Firmware's format of a blank
store leaves it torn, and a machine on a torn store sits in the ROM's serial
console behind a black screen; nothing carries a store across
`machine.boot`, so that cannot reach a later run
(`tests/integration/tnt-nvram-lifetime`).

### 3.4 Control's depth record

`gc.control_depth` (8/16/32) reads and writes the depth in the Control
driver's `'gprf'` Name Registry record (`$1409`; the depth byte at `$1410`,
0 = 256 colours, 2 = millions). With no record yet it writes the one the
driver's first save would write for the monitor on the port, so a fresh
7500 comes up in 256 colours. The record helpers are in `control.c`.

## 4. Object-model / shell surface

| Path | What it is |
|---|---|
| `….gc` | the chip, with the interrupt controller's attributes ([macio.md](../ppc/macio.md) §4) and `control_depth` |
| `….gc.nvram` | the 8 KB store: `peek(addr)`, `poke(addr, bytes)`, `dump(addr, n)`, `snapshot()`, `restore(bytes)`, `clear()` (the battery pull: back to the factory store), `getenv`/`setenv` (Open Firmware variables, the partition re-checksummed), `startup_disk` (Mac OS's default startup device as a SCSI ID, XPRAM `$78`–`$7B`, `-1` = none) |
| `….gc.dma`, `….gc.floppy`, `….gc.ethernet`, `….gc.sound`, `….gc.scsi[n]` | the cells |

A `poke` followed by `machine.restart` is what the machine boots on; a
`poke` followed by `machine.boot` is lost with the old machine.

## 5. Checkpointing

The block is the interrupt banks (`macio_pic_save`), the NVRAM bank port
and the PCI header. The store is the `nvram` child's block; the cells
(`dma`, `floppy`, `ethernet`, `sound`, `scsi[n]`, `gbus`, `lcd`) save their
own.

## 6. Testing

Unit `tnt_gc`: the interrupt block in both modes, NVRAM banking, BoxID,
island DBDMA routing. Integration: every TNT row; `tnt-nvram-lifetime`; `tnt-imagewriter`;
`pm7500-76-8bpp-restart` (the depth record and a formatted store across a
power cycle).

## 7. Known debts

- The AWACS codec's own interrupt (source 17) is never raised.
- The ESCC's SDLC DBDMA loopback does not deliver what the Network Server
  diagnostic expects as the 80th byte of its frame (`$28`); what the real
  ESCC does at the end of a DMA-fed SDLC frame is not known.

## 8. See also

- [macio.md](../ppc/macio.md) — the shared interrupt controller and cells
- [tnt.md](tnt.md), [control.md](control.md), [gbus.md](gbus.md)
- [core/peripherals/cuda.md](../../core/peripherals/cuda.md),
  [core/peripherals/swim3.md](../../core/peripherals/swim3.md),
  [core/peripherals/mace.md](../../core/peripherals/mace.md)
