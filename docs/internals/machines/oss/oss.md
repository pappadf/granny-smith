# The OSS family — the Macintosh IIfx

`src/machines/oss/` models the Macintosh IIfx, a family of one: `oss.c`
and `oss.h` (the OSS interrupt controller), `iifx.c` (the machine: the
board, its I/O island, the FMC, the overlay, the IOPs' and the SCSI DMA
wrapper's wiring) and `iifx_scsi_dma.c` (the SCSI DMA wrapper,
[iifx_scsi_dma.md](iifx_scsi_dma.md)). Hardware reference:
[iifx.md](../../../reference/machines/iifx/iifx.md) (the machine, which
carries the family role), [iop.md](../../../reference/machines/iifx/iop.md),
[pic.md](../../../reference/machines/iifx/pic.md) and
[scsi-dma.md](../../../reference/machines/iifx/scsi-dma.md).

## 1. Responsibilities & design

The IIfx has no VIA2. Every interrupt source reaches the OSS, which assigns
each a programmable level and drives the CPU's IPL from the highest pending
one. Serial and floppy sit behind two I/O processors (the SCC IOP and the
SWIM IOP, the shared IOP model), and SCSI behind a DMA wrapper around the
5380. The board keeps the FMC's ROM-mirror test mode, the OSS-extension
registers and the RPU probe; the shared 68k board code
(`runtime/m68k_board.c`) provides the access-triggered ROM overlay and the
I/O island engine.

## 2. Key types & files

| Name | What it is |
|---|---|
| `oss_t` (`oss.c`) | the OSS: fifteen source levels, the pending map, the ROM-control and counter registers |
| `oss_set_source`, `oss_set_source_mask`, `oss_highest_ipl` | a source's request; the IPL the CPU sees |
| `oss_changed`, `oss_control` | the OSS's outputs: a pulse when the pending map or a level changes, and each ROM-control write |
| `iifx_state_t` (`iifx.c`) | the board: the overlay, the island, the FMC invert state, the OSS-extension registers, its peers |
| `iifx_oss_irq_changed` | recomputes the CPU's IPL from the OSS |
| `iifx_oss_control` | the ROM-control write: soft power-off (bit 7) and the FMC invert (bit 3) |
| `iifx_apply_fmc_rom_invert` | the ROM-mirror invert window at `$40008000`–`$4000FFFF` |
| `iifx_io_bind` | the island's devices bound to the board |

## 3. Behaviour/algorithms

### 3.1 The OSS

Fifteen sources, each with a level register at `+$000`–`+$00E` (three bits).
The pending map is the interrupt-status longword at `+$200`–`+$203`; the CPU's
IPL is the highest level among pending sources (`oss_highest_ipl`), and any
change to the map or a level recomputes it through the board. Reading
`+$207` acknowledges the 60 Hz source (10); an inspection (`peek`) does not.

The counter at `+$208`–`+$20F` is a free-running microsecond count derived
from emulated time, not stored as a running value: a read adds the elapsed
time to its base, and a write of the counter-control register (bit 0 stops
it) rebases it, so reads have no side effect.

Writing a non-zero level to the 60 Hz source's register (`+$0A`) sets its
pending bit, and writing 0 clears it; the change notifies the board even when
the bit was already set, because the IPL depends on the level. This is
fitted to POST phase `$92` (at `$4084306E`), which walks the level from 6
down to 1 and expects each autovector; no document describes it.

### 3.2 ROM control and the FMC invert

The ROM-control register (`+$204`) keeps five read/write bits; bit 7 is a
write-only soft power-off strobe. Bit 3 drives an FMC test mode that POST
phase `$90` uses: the first 0→1 transition after power-on makes reads from
`$40008000`–`$4000FFFF` return the complement of the ROM bytes, and the next
write that clears the bit ends it until the next power-on.

### 3.3 Interrupt sources

The 5380's interrupt reaches the OSS through the SCSI DMA wrapper, gated by
the wrapper's `INTREN` (source 9, [iifx_scsi_dma.md](iifx_scsi_dma.md)); the
IOPs, the ASC, VIA1, the NuBus slots and the 60 Hz tick each drive their
own source.

## 4. Object-model / shell surface

| Path | What it is |
|---|---|
| `machine.board.oss` | the OSS, with the interrupt controller's attributes, `source_levels`, `rom_ctrl`, `counter_ctl`, `counter` |
| `machine.board` | the IIfx board |
| `machine.scsi`, `machine.scsi_dma` | the 5380 and its DMA wrapper |
| `machine.scc_iop`, `machine.swim_iop` | the two I/O processors |
| `machine.floppy`, `machine.sound`, `machine.nubus` | the floppy, the ASC, the six NuBus slots |

## 5. Checkpointing

The OSS's block is its plain-data prefix: levels, pending map, ROM control,
counter control and the counter's base. The board's block is the overlay
flag, the FMC invert, the OSS-extension registers and the FMC's
transition state; its load re-applies the overlay and the invert to its own
decode.

## 6. Testing

`suite-iifx` (the chime and the System boots), `iifx-install-76`,
`iifx-mactest`, `iifx-marathon`, `iifx-appletalk-afp` (LocalTalk through
the SCC IOP) and `iifx-aux3-x11` (A/UX, which drives the SCSI DMA engine in
both directions).

## 7. Known debts

- The OSS's input-status register (`+$206`) reads 0.
- The 60 Hz self-test behaviour (§3.1) is fitted to one POST phase.

## 8. See also

- [iifx_scsi_dma.md](iifx_scsi_dma.md) — the SCSI DMA wrapper
- [core/peripherals/scsi.md](../../core/peripherals/scsi.md)
- [reference/machines/iifx/iifx.md](../../../reference/machines/iifx/iifx.md)
- The I/O processors' 65C02 is not emulated: their firmware is modelled by
  its effects, so a program that loads code of its own into one never runs.
  MacTest for the IIfx does, and reports "SCC I/O Controller Functions Test
  FAILED!"; the tests it would run after that are not reached.
