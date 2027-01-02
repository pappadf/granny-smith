# TNT family — Power Macintosh 7200/7300/7500/7600/8500/8600/9500/9600 and the Network Servers

`src/machines/tnt/` models the second-generation PCI Power Macintosh
platform ("TNT"): `tnt.c` (the board object, the family descriptor and the
slot tables more than one model uses), `tnt.h` (the board descriptor, the
interrupt numbers and the strap macros), one file per model (`pm7200.c` …
`pm9600.c`, `ans500.c`, `ans700.c`) and one file per chip, each with its
own page: [hammerhead.md](hammerhead.md), [bandit.md](bandit.md),
[grand_central.md](grand_central.md), [control.md](control.md),
[platinum.md](platinum.md), [gbus.md](gbus.md). `tnt_mace.c` wires the
MACE Ethernet. The machine-independent PowerPC spine — the core, Cuda, the
family descriptor and the mac-io controller — is in `src/machines/ppc/`.
Hardware reference: [tnt.md](../../../reference/machines/tnt/tnt.md)
(family), the machine pages beside it, and
[ans.md](../../../reference/machines/ans/ans.md) for the Network Servers.

## 1. Responsibilities & design

The family builds a TNT board around a PowerPC core with no 68k CPU:
`config_t.cpu` is NULL, as on PDM, and everything from chipset probing to
the device tree is guest code — the ROM's Open Firmware runs on the
emulated core and sizes memory, assigns BARs and builds the tree itself.
The model's job is to present the chipset registers that firmware reads,
with the values a real board reads back.

Ten profiles share one board model. The board descriptor
(`tnt_board_desc_t`, `tnt.h`) carries every difference between them, so no
code tests a model name:

| Field | What it selects |
|---|---|
| `kind` | Macintosh board or Network Server (`TNT_BOARD_SHINER`) |
| `platinum` | Platinum in Hammerhead's and Control's place (the 7200) |
| `has_chaos` | the Chaos bridge and its VCI bus (the onboard-video boards) |
| `has_mesh` | MESH on the Macintosh boards; the Network Servers and the 7200 have none |
| `l2_kb` | the L2 size Hammerhead's `+$E0` reports |
| `vram_kb` | Control's or Platinum's fitted VRAM |
| `hh_r20`, `hh_r30`, BoxID straps | the identity bits (`TNT_HH_R20_*`, `TNT_BOXID_*` in `tnt.h`) |
| `bus_hz` | the bus clock; the 604's timebase runs at a quarter of it |

What the Macintosh models share is written once in `tnt.h`:
`TNT_MAC_PROFILE_COMMON` (bus width, ROM size, LocalTalk, the SuperDrive,
the family and its NVRAM check), `TNT_CPU_601` / `TNT_CPU_604`,
`TNT_MAC_BOARD_COMMON` (the `$39` Hammerhead identifier, MESH, Chaos) and the
strap macros, each with the bit it sets and why.

The family plugs into the shared PowerPC build through its `ppc_family_t`
descriptor (`tnt_family`, `tnt.c`): `tnt_core_opts` (the CPI and the
timebase strap), `tnt_emit_board`, `tnt_place` (the floppy under Grand
Central), `tnt_connect` (Control's clock synthesiser on Cuda's I2C bus),
`tnt_take_core`, `tnt_set_source` (a PCI slot's interrupt line) and
`tnt_tick` (the frame tick's TNT share, after the shared VIA1 CA1 pulse).

The Network Servers are boards of this family, not a family of their own:
their I/O subtree is the 9500's, and `tnt_board_desc_t.kind` is the seam, as
it is between a 7500 and a 9500. [gbus.md](gbus.md) and
[ans500.md](ans500.md) cover what they add.

## 2. Key types & files

| File | Holds |
|---|---|
| `tnt.h` | `tnt_board_desc_t`, `tnt_board_t`, the Grand Central interrupt numbers (`TNT_INT_*`, `ANS_INT_*`), the strap and profile macros |
| `tnt.c` | the board object (`machine.board`), the family descriptor, the shared slot tables (`tnt_pci_slots_1bandit`, `tnt_pci_slots_9500`, `ans_pci_slots`), the NVRAM seed (`tnt_nvram_seed`) |
| `pm7200.c` … `pm9600.c`, `ans500.c`, `ans700.c` | one board descriptor and one profile each |
| `hammerhead.c`, `bandit.c`, `grand_central.c`, `control.c`, `tnt_fb.c`, `platinum.c`, `gbus.c`, `lcd.c` | the chips, see their pages |
| `tnt_mace.c` | the MACE Ethernet wiring (§3.7) |
| `../ppc/macio.c` | the mac-io core Grand Central shares with Heathrow ([macio.md](../ppc/macio.md)) |
| `../ppc/nvram8k.c`, `../ppc/of_nvram.c` | the 8 KB NVRAM and its factory store |
| `../ppc/ppc_build.c` | the PowerPC core spine the PDM, TNT and Gossamer families share |

## 3. Behaviour/algorithms

### 3.1 Memory map

The physical map ([tnt.md](../../../reference/machines/tnt/tnt.md) §3.1):

```
$00000000-RAM top   DRAM, wherever the Hammerhead bank base registers put it
$80000000-$8FFFFFFF Bandit 1 PCI memory, dispatched to the slot cards' BARs
$90000000-$9FFFFFFF Chaos/VCI memory (Bandit 2's on the 9500)
$F0000000-$F1FFFFFF Chaos bridge and display-bus device space
$F2000000-$F2FFFFFF Bandit 1: PCI I/O (8 MB), config ports at +$800000/+$C00000
$F3000000-$F3FFFFFF Bandit 1 pass-through memory: Grand Central at the base
$F4000000-$F5FFFFFF Bandit 2 (9500): PCI I/O and ports, then pass-through
$F8000000           Hammerhead (or Platinum) register window
$FFC00000-$FFFFFFFF the 4 MB ROM (reset vector $FFF00100)
```

An access to a PCI memory window that no BAR decodes takes a recoverable
transfer error ([bandit.md](bandit.md) §3.2).

### 3.2 Endianness

The memory map stays big-endian. Each little-endian register block (the
interrupt block, BoxID, the Bandit and Chaos config ports, DBDMA, AWACS,
Control) swaps at its edge with `TNT_LE32`, the family's only swap point.
Byte-wide cells on `$10` and `$200` centres need no swap and take byte
accesses only. Bandit's endian bit, which reverses the byte lanes for a
little-endian client, is [bandit.md](bandit.md) §3.3.

### 3.3 PCI slot topology

Each model names a `pci_slot_decl_t` table that the profile encoder and the
build's slot planning (`pci_plan_slots`, `pci_emit_slots`) share, so
`catalog.profile`'s `pci_slots` block and the runtime cannot drift. Every
Power Macintosh table opens with Bandit 1's three sockets
(`TNT_BANDIT1_SOCKETS`). Sockets are devices 13/14/15 on their bridge's bus,
and each socket's INTA–D (tied together per slot, so no swizzle) reaches a
Grand Central external ([bandit.md](../../../reference/machines/tnt/bandit.md)
§3.2, §3.9):

| Model | Sockets | Devices | GC interrupts | Built in |
|---|---|---|---|---|
| 7500 / 8500 / 7600 / 8600 | A1 B1 C1 (Bandit 1) | 13 14 15 | 23 24 25 | VCI: Control at device 11 |
| 9500 / 9600 | A1 B1 C1 + D2 E2 F2 | 13 14 15 on each bus | 23 24 25 / 27 28 29 | VCI: Control at device 11, only with no display card seated |
| 7200 | A1 B1 C1 | 13 14 15 | 23 24 25 | Platinum (not PCI) |

The lines are level-sensitive; `tnt_set_source` drives the Grand Central
source and the interrupt block's change semantics do the rest
([macio.md](../ppc/macio.md) §3.1). A populated socket also sets
its BoxID presence pin (`+$1A000` bits 0–5, bit *n*−1 for slot *n*); the
bit assignment is the model's choice
([tnt.md](../../../reference/machines/tnt/tnt.md) §7). Which cards fit a
socket is computed from the card registry (`pci_card_fits_socket`).

On the 9500 and 9600, Control is a stand-in for a display the real machine
does not have: the `VCI` builtin entry materialises only when no socket
supplied a display card, and Bandit 2 takes `$90000000` when the VCI bus is
empty ([bandit.md](bandit.md) §3.4).

### 3.4 Machine identity

The ROM identifies the machine twice
([hammerhead.md](../../../reference/machines/tnt/hammerhead.md) §4.3,
[tnt.md](../../../reference/machines/tnt/tnt.md) §2.6): its 68k routine from
Hammerhead `+$00`, `+$20` bit 30 and BoxID bit 11, and Open Firmware from
Hammerhead `+$20` byte 0 and BoxID bit 13. The strap macros set those bits
per board; an unrecognised box gets `compatible "AAPL,????"` and no Chaos
or Control nodes, so a wrong strap shows as a black screen.

BoxID bit 8, the factory-test strap, idles high on every board. POST tests
it on every boot whose NVRAM log already carries its `'RobG'` signature,
and a clear bit enters the ROM's Serial Test Manager instead of Open
Firmware ([grand-central.md](../../../reference/machines/tnt/grand-central.md)
§2.5, §5).

### 3.5 Boot

The cold boot is the ROM's: the boot program at `$FFF00100` calls POST,
programs Hammerhead's timing row and the L2, then calls Open Firmware,
which probes the chipset, sizes memory, formats a blank NVRAM and enters
the NanoKernel; the 68k emulator then runs the Toolbox ROM
([tnt.md](../../../reference/machines/tnt/tnt.md) §2.7).
`tests/integration/tnt-rom-ladder` asserts the markers of that ladder
(§6).

The CPU core runs the 604 at CPI 2 (`TNT_CPI`). POST measures the clock by
timing a loop against the timebase, so it reports half the profile's
clock; the Network Server LCD shows `075MHz 604` for a 150 MHz 700, and the
rows assert what the ROM prints. The 601's RTC input keeps the PDM
7,833,600 Hz strap; the 604's timebase runs at a quarter of the bus clock.

### 3.6 The 1997 boards

`pm7300.c`, `pm7600.c`, `pm8600.c` and `pm9600.c` are the 7500/8500/9500
boards with the 1997 processor cards: a 200 MHz part on a 50 MHz bus and
the L2 the developer note fits (256 KB; 512 KB on the 9600). The 1997 ROMs
carry the 1995 Open Firmware image and identification routine byte for byte
([tnt.md](../../../reference/machines/tnt/tnt.md) §6.5), so each board takes
its predecessor's straps: the 7300 and 7600 the 7500's, the 8600 the
8500's, the 9600 the 9500's (and its six-slot table).

- **The CPU is the 604 with its default PVR (`$0004`), not a 604e.** Under
  a 604e PVR, POST reads HID1's PLL configuration, which the core implements
  only on the 750; the read takes a program exception and POST stops at its
  `$700` trap. `TNT_CPU_604` carries the note.
- **The 7300's Gestalt 109 comes from the System.** System 7.6 and Mac OS 8.1
  patch BoxFlag `$3E` to `$67` when BoxID bit 15 reads clear
  ([pm7300.md](../../../reference/machines/tnt/pm7300.md) §1); `pm7300` straps
  that bit low, the one bit that differs from the 7600.
- **One processor.** The 9600/200MP's second CPU is not modelled;
  Hammerhead's ArbConfig reports TwoCPU clear.

### 3.7 Ethernet

The MACE at Grand Central `+$11000` is the shared Curio core
([mace.md](../../core/peripherals/mace.md)), wired by `tnt_mace.c` to DBDMA
channels 2/3 and Grand Central source 14, its AAUI port cabled to the
AppleTalk network's EtherTalk port as on the AV, PDM and G3 boards (the
cable is unplugged before the core is freed).

- **Transmit**: channel 2's bytes are the core's FIFO-direct transmit, the
  OUTPUT_LAST its EOF; s5 is XMTSV, which Rhapsody DR2's driver waits on.
- **Receive**: channel 3 reads the FIFO location as a stream
  (`mace_rx_stream`): the frame (FCS included unless stripped), then its
  four status bytes RFS0-RFS3, and the frame's end completes the INPUT_LAST
  early (`in_end`), so the residual count locates the status at the
  buffer's end, where the Linux and Darwin drivers read the length.  A
  frame reaches the channel one wire time after it arrives (10 Mb/s plus
  the gap), through the `rx` event of the MACE's class, never inside the
  call that queued it (a loopback frame is queued from channel 2's
  OUTPUT_LAST).  With no descriptor ready the frame waits in the MACE.
- **The address PROM** at `+$19000` (Grand Central's device 9) holds
  Apple's layout on every board (`tnt_eprom_fill`): the address, `$AA`, its
  inverted checksum, the address inverted, `$55`, its checksum.  On the
  Network Servers the GBUS decodes the window (the MP doorbell shares the
  chip select); on the Macintosh boards Grand Central does.  Mac OS's
  Ethernet driver fails its open ("An error occurred attempting to use
  Ethernet") without it.

## 4. Object-model / shell surface

| Path | What it is |
|---|---|
| `machine.board` | the TNT board (`tnt.c`): board straps, Control's clock synthesiser when there is no Control |
| `machine.board.hammerhead` / `machine.board.platinum` | the memory controller ([hammerhead.md](hammerhead.md), [platinum.md](platinum.md)) |
| `machine.board.pci_bridge[n]` | the Bandits; `pci_bridge[0].gc` is Grand Central ([grand_central.md](grand_central.md)) |
| `machine.board.display_bridge.display` | Control ([control.md](control.md)) |
| `….gc.nvram` | the 8 KB NVRAM: `peek`, `poke`, `dump`, `snapshot`, `restore`, `clear`, `getenv`, `setenv`, `startup_disk` ([grand_central.md](grand_central.md) §3.3) |
| `….gc.gbus`, `….gc.lcd` | the Network Servers' GBUS island and front panel ([gbus.md](gbus.md)) |
| `machine.interrupt_switch` | the programmer's interrupt switch, Grand Central source 20 (`macio_interrupt_switch`) |

## 5. Checkpointing

On the boards with no Control (the 7200 and the Network Servers) the board
object saves Control's clock synthesiser, which Cuda's I2C writes still
reach (`board_synth_save`). Each chip saves its own block;
see the chip pages. The NVRAM is part of Grand Central's state and follows
the machine, not the process (§3.5 of [grand_central.md](grand_central.md)).

## 6. Testing

| Row | What it holds |
|---|---|
| `tnt-rom-ladder` | the cold-boot ladder on the 7500 up to the gray desktop: identity, the 60.15 Hz tick, Open Firmware's beep through DBDMA and AWACS against a WAV golden, the interrupt block's mode-1 registers, Control's desktop against a screen golden; the interrupt switch raising source 20 |
| `suite-tnt` | 7500, 8500 and 9500 from disk and floppy to the Finder, with the startup chime; `pm7500-76-8bpp-restart` (a formatted store across a power cycle); `pm9500-76-mach64` (a seated display card in place of Control) |
| `suite-tnt-1997` | Mac OS 8.1 on the 7300, 7600, 8600 and 9600; System 7.6 on the 7600 under the 1995 ROM |
| `suite-pm7200` | the Catalyst board ([platinum.md](platinum.md) §6) |
| `tnt-pci-slots`, `tnt-pci-scsi-card`, `tnt-monitor`, `tnt-nvram-lifetime` | slot topology, a SCSI card in a socket, the monitor straps, the NVRAM's lifetime |
| `pm8500-os2-install`, `pm8500-os2-installed-boot` | OS/2 Warp (PowerPC) installed on a stock 8500 from the [powermac-os2](https://github.com/pappadf/powermac-os2) CD and floppy, then booted to its desktop (extended, media-gated) |
| Network Server rows | [ans500.md](ans500.md) §3 |
| unit `tnt_gc`, `dbdma` | the interrupt block and NVRAM banking; the DBDMA engine |

## 7. Known debts

- The 601's RTC input keeps the PDM 7,833,600 Hz value; no row measures it.
- The 604e (PVR `$0009`, HID1) and the 9600's second processor are not
  modelled (§3.6).
- No AV hardware (Plan B video-in, Sixty6).  Board Register 2 (`+$1E000`)
  reports the 8500's and 8600's TV-out jacks as empty, so Mac OS does not
  open a second, invisible desktop on them.
- Undriven interrupt sources are marked "not modelled" at their definitions
  in `tnt.h` (`TNT_INT_AWACS`, `ANS_INT_ERROR`).

## 8. See also

- [hammerhead.md](hammerhead.md), [bandit.md](bandit.md),
  [grand_central.md](grand_central.md), [control.md](control.md),
  [platinum.md](platinum.md), [gbus.md](gbus.md), [ans500.md](ans500.md)
- [gossamer.md](../gossamer/gossamer.md) — the G3 family on the same mac-io core
- [pdm.md](../pdm/pdm.md) — the first PowerPC family
- [core/cpu/ppc.md](../../core/cpu/ppc.md) — the 601 and 604 core models
- [core/peripherals/swim3.md](../../core/peripherals/swim3.md),
  [core/peripherals/mace.md](../../core/peripherals/mace.md),
  [core/peripherals/pci.md](../../core/peripherals/pci.md)
