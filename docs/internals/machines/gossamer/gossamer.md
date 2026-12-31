# Gossamer family — the beige Power Macintosh G3

`src/machines/gossamer/` implements the beige Power Macintosh G3 platform
("Gossamer"): a PowerPC 750 behind Motorola's MPC106 ("Grackle") host
bridge, and Apple's Heathrow I/O controller as a PCI function.  As on TNT,
`config_t.cpu` is NULL and the ROM's own Open Firmware probes the machine
and builds the device tree on our CPU core; the classic 68k world exists
only as ROM code the NanoKernel's emulator runs.

Models: `pmg3dt` (desktop, 266 MHz 750, 512 KB L2) and `pmg3mt` (mini tower
and Server G3, 300 MHz, 1 MB L2), both on the Rev C logic board and the Rev C
ROM (`$78F57389`, Open Firmware 2.4); the Rev A ROM (`$79D68D63`, 2.0f1)
boots on the same board model, with the earlier revision of the Rage Pro
(`$5C`; the Rev C board's Turbo is `$7C`), the newest its ATI driver knows.  The
first Rev A boards carried a Rage II+, which is not modelled.  Hardware facts live in the reference pages
— [g3.md](../../../reference/machines/g3/g3.md) for the family,
[dbdma.md](../../../reference/machines/tnt/dbdma.md) and
[grand-central.md](../../../reference/machines/tnt/grand-central.md) for
the inherited cells — and are cited from there, not restated.

## 1. Responsibilities & design

The family builds a Grackle host bridge, a Heathrow I/O controller and the
cells behind it, and lets the ROM's Open Firmware do the rest. Heathrow's
interrupt controller, DBDMA port and shared cells are the mac-io core
Grand Central also uses ([macio.md](../ppc/macio.md)); the family plugs into
the shared PowerPC build through its `ppc_family_t` descriptor, as TNT does.

The shared core models carry the rest: `core/cpu/ppc` with the 750 deltas
(L2CR, HID1, THRM, the performance monitor — see
[ppc.md](../../core/cpu/ppc.md)), `core/peripherals/dbdma.c` (thirteen
channels), `davbus.c` in its Screamer face, `scsi_mesh.c`, `scc.c`,
`swim3.c` (fed through the SWIM3 byte ring and DBDMA port the TNT boards
share, `machines/ppc/swim3_dbdma.c`, which empties the ring when the
driver stops the channel), and the Rage Pro face of `pci/cards/mach64gx.c`.

## 2. Key types & files

| File | What it models |
|---|---|
| `gossamer.c` | The family: its `ppc_family_t` descriptor (`gossamer_family`: `gos_core_opts`, `gos_emit_board`, `gos_place`, `gos_connect`, `gos_take_core`, `gos_tick`), the board object (`machine.board`) with its board-register window and bus reset, the frame tick, the storage declarations, the NVRAM seeding (`gos_nvram_seed`) and the PCI slot table (three slots plus the on-board ATI as slot "F1"). |
| `grackle.c` | The MPC106: its configuration registers behind the little-endian `CONFIG_ADDR`/`CONFIG_DATA` ports, the memory bank registers the RAM decode is rebuilt from, the PCI windows, the board-register page at `$FF000000`, and `machine.board.grackle`. |
| `heathrow.c` | The I/O controller: its PCI header (`$106B:0010`, BAR0 512 KB), the two-bank interrupt controller, the feature-control and control-block registers, the NVRAM window, the cell decode (a byte range table, `hr_io_ranges`, on the shared I/O engine `machines/runtime/board_io.c`; the little-endian 16/32-bit faces keep their own paths), its children (the DBDMA engine, the NVRAM, the Cuda's I2C bus, SWIM3, MESH, the Screamer, ATA and BMAC) and the VIA/Cuda, SCC, MESH and SWIM3 glue, `machine.board.grackle.heathrow`. |
| `gossamer_i2c.c` | The Cuda's I2C bus: the DIMMs' SPD EEPROMs (built from the RAM size), the personality card's ID EEPROM, and the TDA7433 audio processor the sound path's volume goes through (below). |
| `gossamer_ata.c` | Heathrow's two ATA cells on the core channel model ([ata.md](../../core/peripherals/ata.md)), the ATAPI back end, `machine.board.grackle.heathrow.ata`. |
| `gossamer_bmac.c` | The Ethernet cell on the core BMAC model ([bmac.md](../../core/peripherals/bmac.md)): the 16-bit bus edge, the FCR enable and reset, `machine.board.grackle.heathrow.ethernet`. |
| `pmg3dt.c`, `pmg3mt.c` | The profiles: CPU clock, PVR and HID1 straps, the board-register value, RAM options, the ATI identity, the personality card. |

## 3. Behaviour/algorithms

### 3.1 Sound

Sound on this board is the Screamer codec passing through to a TDA7433
audio processor on the I2C bus, which drives the speaker, the line-out and
the headphone jacks.  Open Firmware's beep and the Start Manager's chime
leave both codec outputs unmuted, but the Sound Manager's driver keeps the
codec's own speaker output (C) muted, enables the pass-through (register
1's parallel-out bit), and sets volume and mute in the TDA7433 (volume
register 1, front attenuators 3 and 5).  `davbus.c` renders the codec's
live output (C, else A: `awacs_output_gains`) and then the family's stage
after it, `gos_tda7433_gains`; without that stage everything after the chime
would be silent.

### 3.2 The Rage Pro's monitor

The Rage Pro's port offers the 13" RGB (the default) or `monitor="none"`:
with no cable every sense line floats high (sense 7), the chip's FCode
reads "nothing attached", and Mac OS takes its desktop to a PCI display
card instead — how `tests/integration/g3-rage128-macos921` runs 9.2.1
on an ATI Rage 128 alone. With a monitor on both, Mac OS puts the menu bar
on the built-in display and the card's screen is the second desktop.

### 3.3 Interrupt sources

The interrupt controller is [macio.md](../ppc/macio.md) §3.1, with two
banks. DBDMA channel and source decouple on Heathrow: ATA 0/1's channels
11/12 complete on sources 2/3, BMAC's on bank-2 sources 32/33
(`gos_dbdma_source`).

### 3.4 The NVRAM seed

The seeding step (`gos_nvram_seed`, at every build; a restore's load then
replaces the store) writes the configuration into it: the sysparam and the XPRAM startup device
for a SCSI startup disk, then, on the Rev C ROM, Apple's Mac OS X patch
(`use-nvramrc? true`, `load-base 600000`, the Gossamer `nvramrc`,
`boot-command 0 bootr`; g3.md §2.8), and for a startup device on an ATA
bus with a `partition` the `boot-device` that names it
(`/pci@80000000/mac-io@10/ide@20000/@0:3`).  A G3 that has run Mac OS X
carries the same store.  With `boot-device /AAPL,ROM` (no ATA partition,
or a SCSI startup disk) the patch's `bootr` hands straight to the ROM's
Mac OS boot, so Mac OS 8 and 9 start as from a factory store.  Open
Firmware keeps retrying a `boot-device` it cannot boot, so when the startup
disk goes in before the first instruction and its partition holds no
PowerPC boot code (BootX), `gos_startup_medium` puts `/AAPL,ROM` back.  The
document's own `nvram` variables are applied last and win.  The Rev A ROM gets no
patch: its offsets are the Rev C firmware's.

### 3.5 What the guest depends on

- **The SPD read length.**  The boot program reads each DIMM's whole
  EEPROM in one I2C transaction; a short read sent it down the PERCH
  fallback path.
- **Reaching the Open Firmware prompt.**  As on the real machine, the rows
  hold Command-Option-O-F from power-on.  The ADB keyboard re-reports every
  held key after the ROM's bus reset, in press order, and Cuda keeps an
  unclaimed autopoll packet parked until the host takes it; with video
  present the prompt is on the screen, so the rows type `ttya io` on the
  keyboard and talk over SCC channel A from there.
- **MESH holds ACK on the status byte** until the next sequence command, so
  REQ stays low between STATUS and MESSAGE IN; Apple's driver waits for
  exactly that.
- **`mtdec` signals the decrementer** when it turns bit 0 from 0 to 1 —
  the NanoKernel re-posts an expired DEC that way.
- **The Rage Pro's set-up shortcut** `DP_SET_GUI_ENGINE2`, the
  `GUI_STAT` FIFO count and colour host data, all of which ATI's Mac
  accelerator relies on — and the upper half of BAR2, the register
  aperture: the accelerator streams its host data through the second copy
  of the register blocks there, and without it every alert, button and
  menu title drew blank.
- **The Rage Pro's monitor** is the built-in port's choice
  (`displays.builtin.monitor`): the 13" (Apple's 14" RGB sense, the
  default), the 15", 17" and 20" multiple-scan displays or the 21", the
  rows the Mach64 GX's sense table already answers through `GP_IO`.  The
  multiple-scan rows must assemble Apple's extended codes $03/$0B/$23
  (MSB1/2/3, "BC AC AB"): with them the ATI driver in Mac OS X 10.0 offers
  640 x 480 through 1024 x 768 on the 17" and starts at 832 x 624; with any
  other code it sees an unknown display and offers 640 x 480 alone.
- **DBDMA CommandPtr on a parked channel.**  The ATA driver rewrites it
  with RUN set to continue a long transfer.
- **ATA DMA must take time.**  With the device ready at the command write,
  a whole READ DMA — data, INTRQ and the channel's completion interrupt —
  would finish inside the guest's command-register store.  Mac OS 9.2.1's
  ATA Manager then leaks a critical section (the nesting count of the
  enter/exit pair whose first entry sets bit 14 of `$0160`) once paging
  reads run back to back, and the next page fault is refused as one taken
  at interrupt time: a bus error at "Welcome to Mac OS".  The cells' DBDMA
  port moves 4 KB per activation, kicked every 10 us while a DMA
  command is pending, the scheme MESH already uses.
- **LocalTalk under Open Transport** (Mac OS 9's native driver on ESCC
  channel B, frames by DBDMA 6/7) needs four things of the ESCC:
  - each channel interrupts on its own source, ch-a `$0F` and ch-b `$10`
    (`macio_scc_irq`, `scc_irq_channels`).  The driver's handler is bound to
    ch-b alone; with both sources raised, the 68k SCC dispatcher took the
    channel B event first and reset the External/Status latch;
  - only `+$00`–`+$3F` of the `+$13000` aperture reach the cell.  The
    driver writes `$00`, `$01` to `+$A0` before a frame; decoded as A
    control, that left channel A's register pointer at 1, and the driver's
    next "select RR3" landed in WR1 (the decode is shared with Grand
    Central: `ppc/escc_dbdma.c`);
  - the Tx Underrun/EOM External/Status interrupt (WR15 bit 6), raised
    when the frame has drained from the Tx FIFO, not inside the WR0
    "reset Tx underrun/EOM" write that ends it — the driver sets the flag
    its handler checks only after that write;
  - a Special Receive Condition (end of frame) that survives the DMA
    reading the CRC bytes, until Error Reset.

  Without them the G3 sends lapENQ and lapRTS and never a data frame;
  `gossamer-appletalk-afp` pins the whole path.

## 4. Object-model / shell surface

`machine.board.grackle` (the bridge's registers), `machine.board.grackle.heathrow` (the
interrupt controller, FCR, MBCR), `machine.board.grackle.heathrow.nvram` (peek/poke/dump/
snapshot/restore/clear on the 8 KB store), `machine.board`,
`machine.board.grackle.heathrow.scsi` (MESH), `machine.board.grackle.heathrow.ata` and its ATAPI back end `machine.board.grackle.heathrow.ata.atapi`
([ata.md](../../core/peripherals/ata.md) §4), `machine.board.grackle.heathrow.ethernet`
([bmac.md](../../core/peripherals/bmac.md)), the on-board ATI at
`machine.board.grackle.display`, plus the PCI slots under `machine.board.grackle`,
`machine.cpu`, `machine.input`, `machine.screen`.

## 5. Checkpointing

Each object has its own block, keyed by its path ([checkpointing.md](../../core/checkpointing.md)):
Grackle's configuration and address latch, the Heathrow block, the NVRAM,
the I2C state, the Screamer registers, the PCI slots' cards, the MESH bus
and chip, SWIM3, the ATAPI bus, the two ATA channels and BMAC among them;
the disks are their bays' image nodes' blocks.  The NVRAM
(`machine.board.grackle.heathrow.nvram`) survives `machine.reset` and
`machine.restart` because neither destroys the machine (the board
battery), and a new machine (`machine.boot`) gets a new
part. The new part holds what the board's own firmware formats
(`src/machines/ppc/of_nvram.c`, the rule
[grand_central.md](../tnt/grand_central.md) §3.3 gives for TNT): OF 2.4's variables (Rev C; the Rev A
ROM's OF 2.0f1 accepts the same store, its own format differing only in
`diag-device`) and the ROM's parameter RAM defaults (startup device `$6666`,
"no default"). `machine.board.grackle.heathrow.nvram.clear` is the battery pull back to that
store. `machine.board.grackle.heathrow.nvram` also has `getenv` / `setenv` and `startup_disk`
(the Mac OS 9 form, partition byte 1); the depth field is not offered here,
because Mac OS 9 re-applies the depth from its Display Preferences file
shortly after boot.

## 6. Testing

- `gossamer-rom-ladder` — both ROMs from reset to the Start Manager: the
  Grackle and Heathrow programming, the board register, the SPD-sized RAM
  decode, the boot beep against a golden capture, the tick chain, the
  Rage Pro gray desktop, and the multiple-scan displays' extended sense.
- `gossamer-device-tree` — the Open Firmware prompt reached from the
  keyboard, and the device tree checked property by property.
- `gossamer-pci-slots` — the three slots and the on-board ATI: empty
  sockets read all-ones, a card in each slot reaches the device tree with
  its interrupt, and Open Firmware assigns its BARs.
- `suite-gossamer` — both models boot Mac OS 9.2.1 from a SCSI disk to the
  desktop (boot drive, no startup system error, the chime and the
  Screamer output frame count, a golden frame), and a 1.44 MB floppy
  mounts on the desktop.
- `gossamer-bmac` — Open Firmware's own BMAC package: the EEPROM's
  station address as `local-mac-address`, receive and transmit through
  DBDMA, loopback set from Forth, the BOOTP request of `boot enet`.
- `gossamer-checkpoint` — a mid-boot save, a restore in a fresh process
  and the same desktop frame.
- `gossamer-appletalk-afp` — Mac OS 9.2.1 over LocalTalk: the Chooser
  lists the emulated AppleShare server, logs in as Guest and lists the
  volume (§3.5).
- `g3-osx-10-0-finder` — Mac OS X 10.0.3 from the minimal ATA disk in
  the test data (a UDIF, its NVRAM patch and 17" monitor in the sidecar
  configuration): BootX, the kernel, automatic login and the Finder at
  1024 x 768, a golden frame.  It skips until `tests/data-version` pins a
  gs-test-data commit that has the disk.
- Media-gated on the retail Mac OS 9.2.1 CD under `GS_EXTRA_MEDIA_DIR`
  (they skip without it): `g3-cd-boot` (the CD to the Finder as a SCSI
  CD-ROM and as an ATAPI one), `g3-install-scsi` (Drive Setup and the
  installer onto a blank SCSI disk, then that disk booted to the Setup
  Assistant) and `g3-install-ata` (the same install onto an ATA disk, then
  that disk booted from ATA to the Setup Assistant).
- The unit suites `ppc_750`, `scsi_mesh`, `dbdma`, `ata`, `bmac`.

## 7. Known debts

- **BMAC networking is unexercised**: the cell is cabled to the AppleTalk
  network, but its transceiver reports the link down (`link`, the default),
  so the guest does not use it; Mac OS 9 EtherTalk over it has not been
  run.
- **LocalTalk on the SCC through DBDMA** is exercised as far as an
  AppleShare login and volume list; what the ESCC register at `+$A0` does
  is not known, and writes to it are dropped.
- Shut Down from the Finder ends in a system error.
- **Open Firmware cannot read a SCSI disk or CD-ROM over MESH** (a hard
  disk named in `boot-device` hangs the same way, so Mac OS X starts
  from ATA only).  Its MESH
  package (`do-cmd`) programs a transfer only while the bus still shows
  COMMAND after the command sequence's CMDDONE, and its `wait-done` waits
  for CMDDONE alone; the model's target is already in DATA IN by then, so
  the REQUEST SENSE after the CD's unit attention ends in an exception the
  firmware never sees, and `dir`/`boot` of `mesh@10000/@3` hang.  Mac OS 9
  boots a SCSI CD through the ROM's own driver; Mac OS X's BootX needs Open
  Firmware, so its install CD goes on ATA (`ata1` unit 0,
  `ide@21000/@0:9`).

## 8. See also

- [macio.md](../ppc/macio.md) — the mac-io core shared with Grand Central
- [tnt.md](../tnt/tnt.md) — the family this one descends from
- [ata.md](../../core/peripherals/ata.md), [bmac.md](../../core/peripherals/bmac.md)
- [g3.md](../../../reference/machines/g3/g3.md)
