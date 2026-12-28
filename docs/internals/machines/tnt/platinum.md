# Platinum — the Power Macintosh 7200's memory controller and video

`src/machines/tnt/platinum.c` models Platinum, the memory controller and
onboard video of the Catalyst board, the Power Macintosh 7200 (`pm7200.c`),
with its DACula RAMDAC (`machine.board.platinum`, class `platinum`).
Hardware reference:
[platinum.md](../../../reference/machines/tnt/platinum.md),
[pm7200.md](../../../reference/machines/tnt/pm7200.md).

## 1. Responsibilities & design

The 7200 is the family's one board without Hammerhead: the 7500's Bandit
and Grand Central, Platinum at `$F8000000` as memory controller and video,
the DACula in Grand Central's `+$1B000` cell, and the 53C94 as the only
SCSI bus. It is a board delta, not a family: `tnt_board_desc_t.platinum`
makes the family build Platinum where every other board builds Hammerhead
and Control, and `has_chaos` and `has_mesh` are clear. Everything else — the
island decode, DBDMA, Cuda, the interrupt controller, the NVRAM — is shared.

| Where | Hammerhead boards | Catalyst board |
|---|---|---|
| `$F8000000` window | `hammerhead.c` | `platinum.c` (`tnt_plat_read`/`tnt_plat_write`) |
| DRAM decode | `tnt_hh_decode_changed` (26 banks, interleave) | `tnt_plat_remap` (8 bank bases, linear); both on `runtime/ram_banks.c` |
| `$F0000000` / `$F1000000` | the Chaos bridge and its window | no Chaos; `$F1000000` is Platinum's VRAM aperture |
| Grand Central `+$1B000` | RaDACal (`tnt_control_dac`) | DACula (`tnt_platinum_dac`) |
| SCSI | 53C94 on `gc.scsi[0]`, MESH on `gc.scsi[1]` | 53C94 on `gc.scsi[0]` only |
| Display | Control, a PCI card on the Chaos bus | Platinum's display role (`tnt_plat_display`) |

The board builds the controller it has, so neither the `$F8000000` path nor
the DRAM decode tests the board kind per access.

## 2. Key types & files

| Name | What it is |
|---|---|
| `tnt_platinum_t` | the chip: registers, the DIMM inventory, the strap, the VRAM, the palette (`tnt_fb.c`) |
| `tnt_plat_remap` | the DRAM windows and the VRAM view from the registers |
| `plat_bank_inventory` | the RAM carved into banks |
| `plat_vram_map` | the VRAM page mapping for the current organisation |
| `plat_compose`, `plat_frame_ns`, `plat_hunit` | the cursor composite, the retrace period, the horizontal unit |
| `tnt_platinum_class` | the object class |

## 3. Behaviour/algorithms

### 3.1 RAM

The bank base registers hold addresses. POST probes bank *k* at
*k* × 128 MB and re-bases the found banks as running sums; a bank shows its
DRAM aliased up to the next base or 128 MB. `plat_bank_inventory` carves
the RAM size into power-of-two banks of at most 128 MB, one per bank.

### 3.2 VRAM

The soldered 1 MB is a half bank. Under register 20's 64-bit organisation
the VRAM pages route through the half-bank view, which drops the odd
longword of every doubleword; the ROM driver's probe then reads 1 MB and
programs the linear 32-bit organisation, which maps the VRAM straight onto
the page table again. `plat_vram_map` reruns on every register 20 write and
on restore.

### 3.3 Video

- The monitor sense read is inverted
  ([platinum.md](../../../reference/machines/tnt/platinum.md)).
- Pixel 0 is 16 bytes past the scan start; the 16 bytes before each line are
  the DACula's hardware-cursor plane, composited by `plat_compose` with the
  shared cursor code ([control.md](control.md) §3.5).
- The retrace is a level, acknowledged by reading register 35. The ROM
  driver applies its gamma load in the retrace service and the NanoKernel
  dispatches from live levels, so an edge would leave the service unrun.
  The rate comes from the DACula's clock pair over the timing set
  (`plat_frame_ns`).
- The horizontal timing registers count one, two or four dots by mode;
  `plat_hunit` takes the largest unit that fits the pitch.

## 4. Object-model / shell surface

`machine.board.platinum`: the controller and the display. The monitor
choice is the built-in port's, as on Control.

## 5. Checkpointing

The block (`plat_life_save`) is the chip state up to its construction data,
the DIMM inventory, the strap and the VRAM. The load re-decodes the banks
and the VRAM view from the registers just read (`tnt_plat_remap`) and marks
the display stale.

## 6. Testing

`suite-pm7200`: System 7.5.3 (with a checkpoint round trip), System 7.6 and
Mac OS 8.1 from the 53C94 disk to the Finder and About box, and the System
7.6 "Install 1" floppy to the Installer; it asserts BoxFlag `$66`, the
Platinum identifier and 640×480 at 16 bpp on 1 MB of VRAM.

## 7. Known debts

- The board fits only the soldered 1 MB of VRAM (`vram_kb`); no larger
  configuration is offered.

## 8. See also

- [tnt.md](tnt.md), [hammerhead.md](hammerhead.md), [control.md](control.md)
