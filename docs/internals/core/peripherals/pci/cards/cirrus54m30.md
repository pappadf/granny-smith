# Cirrus Logic 54M30 (Apple Network Server on-board video)

The Apple Network Server's soldered-down display controller: a discrete PCI
SVGA part on Bandit 1 at IDSEL 15, with a standard VGA connector, rather than
a framebuffer hung off the memory controller. Modelled in
[`src/core/peripherals/pci/cards/cirrus54m30.c`](../../../../../../src/core/peripherals/pci/cards/cirrus54m30.c);
the machine side (the boot path and the console) is in
[`docs/internals/machines/tnt/ans500.md`](../../../../machines/tnt/ans500.md).
The part's hardware reference page is
[`cirrus-54m30.md`](../../../../../reference/hardware/pci/cards/cirrus-54m30.md).

| | |
|---|---|
| **Card kind** | `cirrus_54m30`, `PCI_ATTACH_PCI`: soldered on the Network Server, where its slot table names it, and a card for any PCI socket besides. With no FCode, Open Firmware builds its generic `pci1013,a0` node and the Mac OS leaves it alone; Windows NT's `cirrus.sys` drives it (`tnt-pci-scsi-card` seats one in an 8500) |
| **Monitor** | In a socket, one choice: `vga` (640×480, sense code 6). The built-in video keeps the monitor by default; `"displays": {"pci_N": {"monitor": "vga"}}` moves it to the card, so the screen shows what an OS driving the card draws |
| **PCI ID** | `1013:00A0`, class `$030000`, revision `$00` |
| **BARs** | BAR0: 16 MB prefetchable memory, the display-memory aperture. BAR1: 512-byte I/O, the relocatable VGA range |
| **Fixed decode** | the legacy VGA block `$3B0`-`$3DF` in I/O space, a strapped claim rather than a BAR |
| **Memory** | 1 MB of DRAM at the bottom of the 16 MB aperture; above it reads zero and writes vanish, except a 128 KB legacy-VGA window mirror at the top (`$FE0000`, `$A0000`-`$BFFFF`) carrying the memory-mapped BLT registers at `$B8000` |
| **ROM** | none |
| **Interrupt** | none (interrupt pin 0) |
| **Depth** | 8 bpp only |

The part is a GD5430/5440-family Alpine die; the register semantics below are
the VGA ones plus the Alpine extensions (Cirrus Logic, *Alpine VGA Family
CL-GD543X/4X Technical Reference Manual*, 4th ed., sections 4.14-4.20).

## 1. Responsibilities & design

The model is one PCI card kind (`cirrus_54m30_kind`) on the shared PCI
layer: config space, BAR sizing and the slot come from
[pci.md](../../pci.md); the card adds its register file, the 1 MB of display
memory, the BitBLT engine and a display that it derives from the CRTC and
sequencer registers (§3.2) rather than from a mode table. Both I/O windows
reach one register file. The display memory is host-backed and
CPU-tracked: CPU stores into it mark the display dirty (`display.h`).

## 2. Key types & files

| File | Holds |
|---|---|
| `src/core/peripherals/pci/cards/cirrus54m30.c` | `c54m30_t` (registers, VRAM, BLT state), the I/O decode, the mode derivation, the BitBLT engine, the card kind and its one monitor, checkpoint |
| `src/core/peripherals/pci.c`, `pci.h` | the card contract it implements (`pci_card_kind_t`, `pci_device_add_fixed_region`) |

## 3. Behaviour

### 3.1 Registers the model decodes

Both I/O windows (BAR1, indexed by the port's low byte, and the legacy block)
reach one register file (`io_read8` / `io_write8`).

The legacy block `$3B0`-`$3DF` is a strapped decode
(`pci_device_add_fixed_region`), not a BAR. The Alpine enables relocatable
I/O only when a pull-down is fitted on MD51 ("Enable Offset", TRM §4.19),
and this board fits none, so the part answers the fixed VGA ports. Open
Firmware still sizes and assigns BAR1 (it lands at `$00010000`, above the 16
bits a Bandit drives), but every real access goes to the fixed addresses.
Without the fixed decode the firmware's write to `$3C4` takes a recoverable
transfer error, and the machine check that follows stops device
installation.

- **Sequencer** `$3C4`/`$3C5`, **CRTC** `$3D4`/`$3D5`, **graphics** `$3CE`/`$3CF`:
  index/data pairs, store and read back. A data write re-derives the mode.
- **Attribute** `$3C0` (write, index and data alternating) and `$3C1` (read).
  Reading Input Status 1 resets the index/data flip-flop.
- **DAC** `$3C8` (write index), `$3C7` (read index), `$3C9` (data): R, G, B per
  entry, latched and stored on B, with auto-advance (the shared RAMDAC
  sequencer, `display_ramdac.h`, with separate write and read indices). Values are six bits; the palette handed to the
  renderer replicates the top two bits into the bottom, so `$3F` becomes `$FF`
  (`c54m30_materialise`).  The Cirrus hidden DAC register (four reads of
  `$3C6`, then the next `$3C6` access) puts the DAC in 8-bit mode (bit 1),
  where values are used as written.
- **Input Status 1** `$3BA`/`$3DA`: not store-and-readback. Bits 3 (vertical
  retrace) and 0 (display enable inactive) are set for the last 1/14 of each
  1/60 s frame of emulated time, from the scheduler's cycle count
  (`status1_value`), so a wait-for-retrace loop ends and a run stays
  deterministic.

- **Miscellaneous Output**: written at `$3C2`, read back at `$3CC`. Bit 0
  selects the colour (`$3D4`/`$3D5`) or monochrome (`$3B4`/`$3B5`) CRTC pair,
  and a driver reads `$3CC` to learn which pair to use. The model folds the
  monochrome pair onto the colour one whatever bit 0 says, so software that
  never writes `$3C2` (and so reads zero from `$3CC` and goes to the
  monochrome addresses) still reaches the CRTC.

Three registers do not behave like storage, and a driver that has to *find*
the chip reads them (Windows NT's `cirrus.sys` does, and `SR15`, before it
claims the adapter):

| Register | Behaviour | Why a driver cares |
|---|---|---|
| `SR06` | writing `$12` unlocks the extensions and reads back `$12`; any other value locks them and reads back `$0F` | the round trip is the presence test |
| `CR27` | read-only `$A0`: bits 7:2 the device (CL-GD5430, agreeing with the `$00A0` PCI device ID), bits 1:0 the revision (0); a write is ignored | the chip ID, and which mode tables apply |
| `SR15` | plain storage, reset 0: "Scratch Pad 3" (TRM §9.11), where a PC's video BIOS records the display memory in bits 3:0 (`2` = 1 MB) | `cirrus.sys` sizes its mode list from it and rejects every mode that does not fit; with no PC BIOS the register reads 0 until the OS writes it (powermac-nt-hal's mode-set writes 2) |

Every other port stores the byte and reads it back.

### 3.2 How the mode is derived

The card has no mode register. `c54m30_update` runs after every
sequencer, CRTC or graphics data write and computes:

| Quantity | Source |
|---|---|
| depth | SR07 bit 0 enables the extended modes; bits 3:1 = `000` is 8 bpp (`c54m30_bpp`) |
| width | (CR01 + 1) x 8, or x 9 when SR01 bit 0 is clear |
| height | CR12, plus CR07 bit 1 as bit 8 and CR07 bit 6 as bit 9, plus 1 |
| stride | CR13 x 8 bytes |
| start | CR0C:CR0D, plus CR1B bit 0 as bit 16 and CR1B bits 3:2 as bits 18:17, in doublewords (x 4 bytes) |

Open Firmware's 640x480 sequence (SR07 = `$F1`, CR01 = `$4F`, CR12 = `$DF` with
CR07 bit 1, CR13 = `$50`) therefore gives 640x480, 8 bpp, 640 bytes per line.

What the model does with a register state it cannot present (`c54m30_update`):

- **Not 8 bpp** (standard VGA, or a 16/24/32 bpp extended mode): nothing
  changes; the last good mode stays, and an extended depth is logged once.
  The card's only advertised depth is 8 bpp. Before any good mode there is none, and
  the display op returns NULL so the machine's primary-display search moves on.
- **A half-programmed CRTC** (zero or oversized width or height, or a stride
  shorter than a line): also ignored until the rest arrives.
- **A start address that runs the raster past 1 MB**: scanning restarts at
  offset 0.
- **A raster larger than 1 MB even from offset 0** (a 2040-byte stride at
  768 lines, say): `display_set_scanout` refuses it and, with no blank buffer,
  the display op returns NULL.

PCI reset clears the register files and palette (not display memory), and with
them the mode: the display op returns NULL until the firmware programs one.

A checkpoint stores the register files, the port latches (the index
registers, the attribute flip-flop, the DAC's position within an entry, and
the hidden DAC register with its `$3C6` read count), the cursor's position and colours, the palette and all of display memory; restore rebuilds the palette and the
scanout from them (`c54m30_checkpoint_restore`). The framebuffer node's base is BAR0's base plus the
byte offset the scanout actually starts at, after the fall-back above.

### 3.3 The BitBLT engine

The Alpine BitBLT engine
(GR31 start/status, GR32's sixteen ROPs, colour expansion, the 8×8 pattern
source and the system-memory BLT, plus the memory-mapped register block at
`$B8000`) runs synchronously into the passive VRAM model — a screen BLT is
finished by the time the write that set the start bit returns, and a driver
polling the busy bit sees completion on its first read.

### 3.4 The hardware cursor

A 32x32 or 64x64 two-plane cursor over the frame (TRM §9.7-9.10 and
Appendix D3); Windows NT's driver draws its pointer with it. SR10 and SR11
hold the position (its low three bits come from bits 7:5 of the index), SR12
the enable, the size and the door to the DAC's extra entries, SR13 the
pattern in the top 16 KB of display memory. While it is on, the display's
`bits` is a copy of the frame with the cursor over it, marked stale at every
VBL and built when a reader asks (`c54m30_present`, `c54m30_compose`); display
memory keeps the guest's pixels. The two cursor colours are true colours in
the extra entries `$0` and `$F`, shown as the nearest palette entries.

## 4. Object-model / shell surface

The card has no class of its own: it is a PCI card node of card class
`display` ([pci.md](../../pci.md)), named "Cirrus Logic 54M30 VGA card",
with one monitor choice, `vga`. The `displays` configuration of the intro
table moves the screen to it.

## 5. Checkpointing

`c54m30_checkpoint_save`/`_restore` write the register arrays (sequencer,
CRTC, graphics, attribute, DAC), the port latches — so a save taken between
an index write and its data access resumes correctly — the pending DAC
sequence, the 1 MB of VRAM and the BLT state. The load clears the derived
display and marks it dirty, so the next frame re-derives the mode from the
loaded registers.

## 6. Testing

[`tests/unit/suites/cirrus54m30/`](../../../../../../tests/unit/suites/cirrus54m30/test.c)
(`make -C tests/unit test-cirrus54m30`) links the card and the real
config-space code and checks the mode derivation above (640x480, 1024x768,
nine-dot clocks, the start address and its extension, and every "no valid
mode" case), BAR sizing, the absent ROM and interrupt, the port behaviour, the
hardware cursor and a checkpoint round-trip.
[`tests/unit/suites/cirrus54m30_blt/`](../../../../../../tests/unit/suites/cirrus54m30_blt/test.c)
covers the BitBLT engine, including the captured Windows NT driver register
block. The boot-level tests are the Network Server rows of
`suite-ans`.

## 7. Known debts

The first two items are the part as fitted, not gaps in the model; the
third is a limit of the display layer.

- **No expansion ROM.** The Open Firmware node is built by `54m30-config` in
  the main ROM, so `rom_size` is 0 and the ROM BAR reads zero (`c54m30_decl`).
- **No interrupt.** Apple states the part has no interrupt line; the
  declaration's interrupt pin is 0, so no Grand Central external
  interrupt is allocated to it.
- **8 bpp only.** Apple: the controller "implements only a little-endian window
  into the packed-pixel frame buffer, hence Big Endian operating systems are
  limited to 8 bits per pixel." At one byte per pixel byte order does not
  matter, so `PIXEL_8BPP` is correct as it stands; deeper modes would need a
  little-endian framebuffer format in the display layer.

## 8. See also

- [cirrus-54m30.md](../../../../../reference/hardware/pci/cards/cirrus-54m30.md) (reference): the part.
- [ans500.md](../../../../machines/tnt/ans500.md): the Network Server's boot path and console.
- [pci.md](../../pci.md): the PCI layer and the card contract.
